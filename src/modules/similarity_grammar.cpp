//===----------------------------------------------------------------------===//
//                         anofox-similarity
//
// modules/similarity_grammar.cpp
//
// DuckDB 2.0+ composable PEG GrammarExtension and legacy DialectExtension
// alias ("similarity") covering all 7 tiers (93 functions) of
// anofox-similarity. Both register from BuildSimilarityGrammarChanges() using
// DuckDB's default tokenizer, zero ReservedKeyword additions, strictly
// Similarity*-prefixed rules, and additive hooks only (zero ReplaceRule on
// core DuckDB rules; JoinClause is never overridden).
//
// Compiles to a clean no-op when ANOFOX_SIMILARITY_HAS_PEG_GRAMMAR == 0
// (DuckDB 1.5.6).
//===----------------------------------------------------------------------===//

#include "modules/similarity_grammar.hpp"

#if ANOFOX_SIMILARITY_HAS_PEG_GRAMMAR

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/grammar_extension.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/peg/dialect_extension.hpp"
#include "duckdb/parser/peg/parsed_grammar.hpp"
#include "duckdb/parser/peg/transformer/peg_transformer.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"

#include <cctype>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace duckdb {
namespace anofox {

namespace {

//===----------------------------------------------------------------------===//
// Shared SQL, ParseResult & AST Helpers
//===----------------------------------------------------------------------===//

string IdStr(const Identifier &id) {
	return id.GetIdentifierName();
}

string QuoteLiteral(const string &s) {
	return "'" + StringUtil::Replace(s, "'", "''") + "'";
}

string QuoteIdent(const string &s) {
	return "\"" + StringUtil::Replace(s, "\"", "\"\"") + "\"";
}

bool IsPlainUnquotedIdentifier(const string &s) {
	if (s.empty()) {
		return false;
	}
	for (size_t i = 0; i < s.size(); i++) {
		const unsigned char ch = static_cast<unsigned char>(s[i]);
		const bool is_utf8 = ch >= 0x80;
		if (i == 0) {
			if (!(std::isalpha(ch) || ch == '_' || is_utf8)) {
				return false;
			}
		} else {
			if (!(std::isalnum(ch) || ch == '_' || is_utf8)) {
				return false;
			}
		}
	}
	return true;
}

string FormatIdentifierSegment(const string &s) {
	return IsPlainUnquotedIdentifier(s) ? s : QuoteIdent(s);
}

string FormatIdentifierPathFromParts(const vector<string> &parts) {
	string out;
	for (size_t i = 0; i < parts.size(); i++) {
		if (i > 0) {
			out += ".";
		}
		out += FormatIdentifierSegment(parts[i]);
	}
	return out;
}

string QualifiedNameToString(const QualifiedName &qn) {
	vector<string> parts;
	if (!qn.Catalog().empty()) {
		parts.push_back(IdStr(qn.Catalog()));
	}
	if (!qn.Schema().empty()) {
		parts.push_back(IdStr(qn.Schema()));
	}
	parts.push_back(IdStr(qn.Name()));
	return FormatIdentifierPathFromParts(parts);
}

string QuoteQualifiedTable(const QualifiedName &qn) {
	string out;
	if (!qn.Catalog().empty()) {
		out += QuoteIdent(IdStr(qn.Catalog())) + ".";
	}
	if (!qn.Schema().empty()) {
		out += QuoteIdent(IdStr(qn.Schema())) + ".";
	}
	out += QuoteIdent(IdStr(qn.Name()));
	return out;
}

string QuoteQualifiedFromParts(const vector<string> &parts) {
	string out;
	for (size_t i = 0; i < parts.size(); i++) {
		if (i > 0) {
			out += ".";
		}
		out += QuoteIdent(parts[i]);
	}
	return out;
}

ParseResult &UnwrapNode(ParseResult &pr) {
	ParseResult *cur = &pr;
	while (true) {
		if (cur->Name() == "Expression" || cur->Name() == "BaseExpression" || cur->Name() == "PrefixExpression") {
			break;
		}
		if (cur->type == ParseResultType::CHOICE) {
			cur = &cur->Cast<ChoiceParseResult>().GetResult();
			continue;
		}
		if (cur->type == ParseResultType::LIST) {
			auto &lp = cur->Cast<ListParseResult>();
			if (lp.GetChildren().size() == 1) {
				cur = &lp.GetChild(0);
				continue;
			}
		}
		break;
	}
	return *cur;
}

void SplitTableColRef(PEGTransformer &transformer, ParseResult &pr, string &table_str_out, string &table_sql_out,
                      string &col_str_out, string &col_sql_out, const char *ctx) {
	auto &ref_lp = UnwrapNode(pr).Cast<ListParseResult>();
	vector<string> parts;
	parts.push_back(IdStr(transformer.Transform<Identifier>(ref_lp, 0)));
	auto &segs_opt = ref_lp.Child<OptionalParseResult>(1);
	if (segs_opt.HasResult()) {
		for (auto &seg_ref : segs_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &seg_lp = UnwrapNode(seg_ref.get()).Cast<ListParseResult>();
			parts.push_back(transformer.Transform<string>(seg_lp, 1));
		}
	}
	if (parts.size() < 2) {
		throw ParserException("%s: expected <table>.<column>, got '%s'", ctx, FormatIdentifierPathFromParts(parts));
	}
	if (parts.size() > 4) {
		throw ParserException("%s: too many identifier parts (expected at most catalog.schema.table.column)", ctx);
	}
	const string col = parts.back();
	parts.pop_back();
	table_str_out = FormatIdentifierPathFromParts(parts);
	table_sql_out = QuoteQualifiedFromParts(parts);
	col_str_out = FormatIdentifierSegment(col);
	col_sql_out = QuoteIdent(col);
}

ParseResult &UnwrapToParens(ParseResult &pr) {
	ParseResult *cur = &pr;
	while (true) {
		if (cur->type == ParseResultType::CHOICE) {
			cur = &cur->Cast<ChoiceParseResult>().GetResult();
			continue;
		}
		if (cur->type == ParseResultType::LIST) {
			auto &lp = cur->Cast<ListParseResult>();
			if (lp.GetChildren().size() == 1) {
				cur = &lp.GetChild(0);
				continue;
			}
		}
		break;
	}
	return *cur;
}

string ExtractFirstToken(ParseResult &pr) {
	ParseResult *cur = &pr;
	while (true) {
		switch (cur->type) {
		case ParseResultType::CHOICE:
			cur = &cur->Cast<ChoiceParseResult>().GetResult();
			break;
		case ParseResultType::LIST: {
			auto &lp = cur->Cast<ListParseResult>();
			if (lp.GetChildren().empty()) {
				return string();
			}
			cur = &lp.GetChild(0);
			break;
		}
		case ParseResultType::OPTIONAL: {
			auto &opt = cur->Cast<OptionalParseResult>();
			if (!opt.HasResult()) {
				return string();
			}
			cur = &opt.GetResult();
			break;
		}
		case ParseResultType::KEYWORD:
			return StringUtil::Upper(cur->Cast<KeywordParseResult>().keyword);
		case ParseResultType::OPERATOR:
			return cur->Cast<OperatorParseResult>().operator_token;
		case ParseResultType::IDENTIFIER:
			return StringUtil::Upper(cur->Cast<IdentifierParseResult>().identifier.GetIdentifierName());
		case ParseResultType::TOKEN:
			return StringUtil::Upper(cur->Cast<TokenParseResult>().text);
		default:
			return string();
		}
	}
}

unique_ptr<SelectStatement> ParseStandardSelect(const string &sql) {
	Parser parser(ParserOptions::Builtin());
	parser.ParseQuery(sql);
	if (parser.statements.size() != 1 || parser.statements[0]->type != StatementType::SELECT_STATEMENT) {
		throw InternalException("anofox_similarity PEG grammar generated invalid SELECT SQL: %s", sql);
	}
	return unique_ptr_cast<SQLStatement, SelectStatement>(std::move(parser.statements[0]));
}

unique_ptr<SelectStatement> WrapAsSqlAudit(const string &sql_text) {
	return ParseStandardSelect("SELECT " + QuoteLiteral(sql_text) + " AS sql");
}

unique_ptr<SelectStatement> MaybeWrapSql(unique_ptr<SelectStatement> stmt, bool is_sql) {
	if (is_sql) {
		return WrapAsSqlAudit(stmt->ToString());
	}
	return stmt;
}

string FormatExprForAudit(const ParsedExpression &expr) {
	if (expr.GetExpressionType() == ExpressionType::FUNCTION) {
		auto &fn = expr.Cast<FunctionExpression>();
		if (IdStr(fn.FunctionName()) == "list_value") {
			bool all_pos = true;
			for (const auto &a : fn.GetArguments()) {
				if (a.HasName()) {
					all_pos = false;
					break;
				}
			}
			if (all_pos) {
				string out = "[";
				for (size_t i = 0; i < fn.GetArguments().size(); i++) {
					if (i > 0) {
						out += ", ";
					}
					out += FormatExprForAudit(fn.GetArguments()[i].GetExpression());
				}
				out += "]";
				return out;
			}
		}
	}
	return expr.ToString();
}

string FormatTableFunctionSqlForAudit(const string &func_name, const vector<FunctionArgument> &args,
                                      const string &where_clause = "") {
	string sql = "SELECT * FROM " + func_name + "(";
	for (size_t i = 0; i < args.size(); i++) {
		if (i > 0) {
			sql += ", ";
		}
		if (args[i].HasName()) {
			sql += IdStr(args[i].GetName()) + " := ";
		}
		sql += FormatExprForAudit(args[i].GetExpression());
	}
	sql += ")";
	if (!where_clause.empty()) {
		sql += " WHERE " + where_clause;
	}
	return sql;
}

unique_ptr<SelectStatement> MakeTableFunctionSelect(const string &func_name, vector<FunctionArgument> args,
                                                    bool is_sql, const string &where_clause = "") {
	if (is_sql) {
		return WrapAsSqlAudit(FormatTableFunctionSqlForAudit(func_name, args, where_clause));
	}
	auto tf = make_uniq<TableFunctionRef>();
	tf->function = make_uniq<FunctionExpression>(Identifier(func_name), std::move(args));
	auto node = make_uniq<SelectNode>();
	node->select_list.push_back(make_uniq<StarExpression>());
	node->from_table = std::move(tf);
	auto stmt = make_uniq<SelectStatement>();
	stmt->node = std::move(node);
	if (where_clause.empty()) {
		return stmt;
	}
	return ParseStandardSelect(stmt->ToString() + " WHERE " + where_clause);
}

unique_ptr<ParsedExpression> MakeFnExpr(const string &func_name, vector<FunctionArgument> args) {
	return make_uniq<FunctionExpression>(Identifier(func_name), std::move(args));
}

FunctionArgument NamedArg(const string &name, unique_ptr<ParsedExpression> expr) {
	expr->SetAlias(Identifier(name));
	return FunctionArgument(Identifier(name), std::move(expr));
}

FunctionArgument NamedStrArg(const string &name, const string &value) {
	return NamedArg(name, ConstantExpression::String(value));
}

FunctionArgument NamedNullArg(const string &name) {
	return NamedArg(name, ConstantExpression::Null());
}

void AppendArgs(vector<FunctionArgument> &dst, vector<FunctionArgument> src) {
	for (auto &a : src) {
		dst.push_back(std::move(a));
	}
}

bool IsStringLiteral(const ParsedExpression &expr) {
	if (expr.GetExpressionType() != ExpressionType::VALUE_CONSTANT) {
		return false;
	}
	return expr.Cast<ConstantExpression>().GetLiteral().kind == LiteralKind::STRING;
}

// Smart lowering #2: UNITS <tbl> -> (SELECT list(u) FROM <tbl> u)
string WrapUnitsSubquerySql(const QualifiedName &qn) {
	return "(SELECT list(u) FROM " + QuoteQualifiedTable(qn) + " u)";
}

unique_ptr<ParsedExpression> WrapUnitsSubqueryExpr(const QualifiedName &qn) {
	auto stmt = ParseStandardSelect("SELECT " + WrapUnitsSubquerySql(qn));
	return std::move(stmt->node->Cast<SelectNode>().select_list[0]);
}

unique_ptr<ParsedExpression> MakeListFromExpressions(vector<unique_ptr<ParsedExpression>> items) {
	vector<FunctionArgument> list_args;
	list_args.reserve(items.size());
	for (auto &item : items) {
		list_args.emplace_back(std::move(item));
	}
	return MakeFnExpr("list_value", std::move(list_args));
}

unique_ptr<ParsedExpression> MakeStringListExpr(const vector<string> &items) {
	vector<unique_ptr<ParsedExpression>> exprs;
	exprs.reserve(items.size());
	for (const auto &s : items) {
		exprs.push_back(ConstantExpression::String(s));
	}
	return MakeListFromExpressions(std::move(exprs));
}

// Smart lowering #4: string literals in SATISFIES / AAS FIND auto-wrap in parse_quantity(...)
unique_ptr<ParsedExpression> WrapQuantityIfLiteral(unique_ptr<ParsedExpression> expr,
                                                     unique_ptr<ParsedExpression> lang_expr = nullptr,
                                                     unique_ptr<ParsedExpression> units_expr = nullptr) {
	if (!IsStringLiteral(*expr)) {
		return expr;
	}
	vector<FunctionArgument> pq_args;
	pq_args.emplace_back(std::move(expr));
	if (units_expr) {
		pq_args.emplace_back(lang_expr ? std::move(lang_expr) : MakeStringListExpr({"en", "de"}));
		pq_args.emplace_back(std::move(units_expr));
	} else if (lang_expr) {
		pq_args.emplace_back(std::move(lang_expr));
	}
	return MakeFnExpr("parse_quantity", std::move(pq_args));
}

vector<FunctionArgument> TransformOptWithOptions(PEGTransformer &transformer, OptionalParseResult &with_opt) {
	vector<FunctionArgument> out;
	if (!with_opt.HasResult()) {
		return out;
	}
	auto &with_list = UnwrapNode(with_opt.GetResult()).Cast<ListParseResult>();
	auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(with_list.GetChild(1)));
	auto opt_prs = PEGTransformerFactory::ExtractParseResultsFromList(inner);
	out.reserve(opt_prs.size());
	for (auto &opt_pr : opt_prs) {
		out.push_back(transformer.Transform<FunctionArgument>(opt_pr.get()));
	}
	return out;
}

vector<unique_ptr<ParsedExpression>> TransformExprListFromParens(PEGTransformer &transformer, ParseResult &parens_pr) {
	auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(parens_pr));
	auto prs = PEGTransformerFactory::ExtractParseResultsFromList(inner);
	vector<unique_ptr<ParsedExpression>> out;
	out.reserve(prs.size());
	for (auto &pr : prs) {
		out.push_back(transformer.Transform<unique_ptr<ParsedExpression>>(pr.get()));
	}
	return out;
}

vector<string> TransformIdentListFromParens(PEGTransformer &transformer, ParseResult &parens_pr) {
	auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(parens_pr));
	auto prs = PEGTransformerFactory::ExtractParseResultsFromList(inner);
	vector<string> out;
	out.reserve(prs.size());
	for (auto &pr : prs) {
		out.push_back(FormatIdentifierSegment(IdStr(transformer.Transform<Identifier>(pr.get()))));
	}
	return out;
}

string MakeQualifiedNameSql(PEGTransformer &transformer, ParseResult &pr) {
	return QualifiedNameToString(transformer.Transform<QualifiedName>(pr));
}

// Note: avoid calling 1-arg Transform<ParsedExpression> on Choice wrapper rules;
// split rules with alternative leading keywords (FROM / TABLE / parens list vs
// BaseExpression) directly in SelectAtom so every child index maps straight to
// DuckDB's registered BaseExpression transform.

struct ColMapping {
	bool present = false;
	string entity_col;
	string feature_col;
	bool has_weight = false;
	bool unweighted = false;
	string weight_col;
};

ColMapping ParseEntityColMapping(PEGTransformer &transformer, OptionalParseResult &opt) {
	ColMapping m;
	if (!opt.HasResult()) {
		return m;
	}
	m.present = true;
	auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(opt.GetResult())).Cast<ListParseResult>();
	m.entity_col = FormatIdentifierSegment(IdStr(transformer.Transform<Identifier>(inner, 0)));
	m.feature_col = FormatIdentifierSegment(IdStr(transformer.Transform<Identifier>(inner, 2)));
	auto &tail_opt = inner.Child<OptionalParseResult>(3);
	if (tail_opt.HasResult()) {
		auto &tail_list = UnwrapNode(tail_opt.GetResult()).Cast<ListParseResult>();
		auto &mode_node = UnwrapNode(tail_list.GetChild(1));
		const string head = ExtractFirstToken(mode_node);
		if (head == "UNWEIGHTED") {
			m.unweighted = true;
		} else {
			m.has_weight = true;
			auto &w_list = mode_node.Cast<ListParseResult>();
			m.weight_col = FormatIdentifierSegment(IdStr(transformer.Transform<Identifier>(w_list, 1)));
		}
	}
	return m;
}

void ApplyColMappingArgs(vector<FunctionArgument> &args, const ColMapping &m) {
	if (!m.present) {
		return;
	}
	args.push_back(NamedStrArg("entity_col", m.entity_col));
	args.push_back(NamedStrArg("feature_col", m.feature_col));
	if (m.unweighted) {
		args.push_back(NamedNullArg("weight_col"));
	} else if (m.has_weight) {
		args.push_back(NamedStrArg("weight_col", m.weight_col));
	}
}

void ParseTverskyParams(PEGTransformer &transformer, ParseResult &parens_pr, unique_ptr<ParsedExpression> &alpha,
                        unique_ptr<ParsedExpression> &beta, const char *ctx) {
	auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(parens_pr));
	auto items = PEGTransformerFactory::ExtractParseResultsFromList(inner);
	for (auto &item : items) {
		auto &lp = UnwrapNode(item.get()).Cast<ListParseResult>();
		const string kw = ExtractFirstToken(lp.GetChild(0));
		auto val = transformer.Transform<unique_ptr<ParsedExpression>>(lp, 1);
		if (kw == "ALPHA") {
			if (alpha) {
				throw ParserException("%s: duplicate ALPHA parameter", ctx);
			}
			alpha = std::move(val);
		} else if (kw == "BETA") {
			if (beta) {
				throw ParserException("%s: duplicate BETA parameter", ctx);
			}
			beta = std::move(val);
		} else {
			throw ParserException("%s: unknown Tversky parameter '%s'", ctx, kw);
		}
	}
}

struct TreeTableClause {
	string nodes_table;
	bool has_attrs = false;
	bool no_attrs = false;
	string attrs_table;
	bool has_index = false;
	string index_table;
};

TreeTableClause ParseTreeTableClause(PEGTransformer &transformer, ParseResult &list_like_pr, idx_t table_idx,
                                     idx_t opts_idx, const char *ctx) {
	TreeTableClause spec;
	auto &lp = list_like_pr.Cast<ListParseResult>();
	spec.nodes_table = MakeQualifiedNameSql(transformer, lp.GetChild(table_idx));
	auto &opts_opt = lp.Child<OptionalParseResult>(opts_idx);
	if (opts_opt.HasResult()) {
		auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(opts_opt.GetResult()));
		auto items = PEGTransformerFactory::ExtractParseResultsFromList(inner);
		for (auto &item : items) {
			auto &opt_node = UnwrapNode(item.get());
			const string head = ExtractFirstToken(opt_node);
			auto &opt_lp = opt_node.Cast<ListParseResult>();
			if (head == "ATTRS") {
				if (spec.has_attrs || spec.no_attrs) {
					throw ParserException("%s: duplicate ATTRS / NO ATTRS option", ctx);
				}
				spec.has_attrs = true;
				spec.attrs_table = MakeQualifiedNameSql(transformer, opt_lp.GetChild(1));
			} else if (head == "NO") {
				if (spec.has_attrs || spec.no_attrs) {
					throw ParserException("%s: duplicate ATTRS / NO ATTRS option", ctx);
				}
				spec.no_attrs = true;
			} else if (head == "INDEX") {
				if (spec.has_index) {
					throw ParserException("%s: duplicate INDEX option", ctx);
				}
				spec.has_index = true;
				spec.index_table = MakeQualifiedNameSql(transformer, opt_lp.GetChild(1));
			} else {
				throw ParserException("%s: unexpected tree table option '%s'", ctx, head);
			}
		}
	}
	return spec;
}

void ResolveAasFromTarget(PEGTransformer &transformer, ListParseResult &lp, idx_t start_idx, bool is_glob,
                          string &from_sql, string &col_sql, const char *ctx) {
	if (!is_glob) {
		string tbl_str;
		string col_str;
		SplitTableColRef(transformer, lp.GetChild(start_idx + 1), tbl_str, from_sql, col_str, col_sql, ctx);
		return;
	}
	auto expr = transformer.Transform<unique_ptr<ParsedExpression>>(lp, start_idx);
	from_sql = "read_blob(" + expr->ToString() + ")";
	col_sql = "content";
}

void CheckNoDuplicateClause(bool &flag, const char *clause_name, const char *stmt_name) {
	if (flag) {
		throw ParserException("%s: duplicate %s clause", stmt_name, clause_name);
	}
	flag = true;
}

template <arena_ptr<TransformResultValue> (*Fn)(PEGTransformer &, ParseResult &)>
arena_ptr<TransformProcess> MakeFinalizeProcess(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, Fn);
}

//===----------------------------------------------------------------------===//
// Shared Rule Transformers
//===----------------------------------------------------------------------===//

arena_ptr<TransformResultValue> TransformSimilarityWithOptionExpr(PEGTransformer &transformer,
                                                                  ParseResult &parse_result) {
	auto &list_pr = parse_result.Cast<ListParseResult>();
	auto name_id = transformer.Transform<Identifier>(list_pr, 0);
	auto val_expr = transformer.Transform<unique_ptr<ParsedExpression>>(list_pr, 2);
	val_expr->SetAlias(name_id);
	return transformer.MakeResult<FunctionArgument>(FunctionArgument(name_id, std::move(val_expr)));
}

//===----------------------------------------------------------------------===//
// Tier 1 Transformers — Inline Expressions (SingleExpression, 32 fns/macros)
//===----------------------------------------------------------------------===//

arena_ptr<TransformResultValue> TransformSimilarityScoreExpr(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	auto q_expr = transformer.Transform<unique_ptr<ParsedExpression>>(lp, 2);
	auto c_expr = transformer.Transform<unique_ptr<ParsedExpression>>(lp, 4);
	auto &metric = UnwrapNode(lp.GetChild(6));
	const string m_head = ExtractFirstToken(metric);

	vector<FunctionArgument> args;
	args.emplace_back(std::move(q_expr));
	args.emplace_back(std::move(c_expr));
	string fn_name;

	if (m_head == "JACCARD") {
		fn_name = "jaccard_similarity";
	} else if (m_head == "CONTAINMENT") {
		fn_name = "containment";
	} else if (m_head == "WEIGHTED") {
		auto &mlp = metric.Cast<ListParseResult>();
		const string w_kind = ExtractFirstToken(mlp.GetChild(1));
		if (w_kind == "JACCARD") {
			fn_name = "weighted_jaccard";
		} else if (w_kind == "CONTAINMENT") {
			fn_name = "weighted_containment";
		} else if (w_kind == "TVERSKY") {
			fn_name = "weighted_tversky";
			auto &opt = mlp.Child<OptionalParseResult>(2);
			if (opt.HasResult()) {
				unique_ptr<ParsedExpression> alpha;
				unique_ptr<ParsedExpression> beta;
				ParseTverskyParams(transformer, opt.GetResult(), alpha, beta, "SIMILARITY SCORE WEIGHTED TVERSKY");
				args.emplace_back(alpha ? std::move(alpha) : ConstantExpression::Number("1.0"));
				args.emplace_back(beta ? std::move(beta) : ConstantExpression::Number("1.0"));
			}
		} else {
			throw ParserException("SIMILARITY SCORE: unsupported weighted metric '%s'", w_kind);
		}
	} else if (m_head == "TVERSKY") {
		fn_name = "tversky_similarity";
		auto &mlp = metric.Cast<ListParseResult>();
		auto &opt = mlp.Child<OptionalParseResult>(1);
		if (opt.HasResult()) {
			unique_ptr<ParsedExpression> alpha;
			unique_ptr<ParsedExpression> beta;
			ParseTverskyParams(transformer, opt.GetResult(), alpha, beta, "SIMILARITY SCORE TVERSKY");
			args.emplace_back(alpha ? std::move(alpha) : ConstantExpression::Number("1.0"));
			args.emplace_back(beta ? std::move(beta) : ConstantExpression::Number("1.0"));
		}
	} else if (m_head == "WL") {
		fn_name = "wl_kernel_similarity";
		auto &mlp = metric.Cast<ListParseResult>();
		auto &opt = mlp.Child<OptionalParseResult>(2);
		if (opt.HasResult()) {
			bool has_depth = false;
			bool has_bom = false;
			unique_ptr<ParsedExpression> depth;
			string bom_table;
			auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(opt.GetResult()));
			auto items = PEGTransformerFactory::ExtractParseResultsFromList(inner);
			for (auto &item : items) {
				auto &ip = UnwrapNode(item.get()).Cast<ListParseResult>();
				const string head = ExtractFirstToken(ip.GetChild(0));
				if (head == "DEPTH") {
					CheckNoDuplicateClause(has_depth, "DEPTH", "SIMILARITY SCORE WL KERNEL");
					depth = transformer.Transform<unique_ptr<ParsedExpression>>(ip, 1);
				} else if (head == "IN") {
					CheckNoDuplicateClause(has_bom, "IN", "SIMILARITY SCORE WL KERNEL");
					bom_table = MakeQualifiedNameSql(transformer, ip.GetChild(1));
				}
			}
			if (depth || !bom_table.empty()) {
				args.emplace_back(depth ? std::move(depth) : ConstantExpression::Integer(3));
			}
			if (!bom_table.empty()) {
				args.emplace_back(ConstantExpression::String(bom_table));
			}
		}
	} else if (m_head == "MAXSIM") {
		fn_name = "maxsim";
	} else if (m_head == "BHATTACHARYYA") {
		fn_name = "bhattacharyya";
	} else if (m_head == "CALIBRATED") {
		fn_name = "calibrated_cosine";
		auto &mlp = metric.Cast<ListParseResult>();
		auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(mlp.GetChild(2))).Cast<ListParseResult>();
		auto floor_expr = transformer.Transform<unique_ptr<ParsedExpression>>(inner, 1);
		args.emplace_back(std::move(floor_expr));
	} else if (m_head == "MINHASH") {
		fn_name = "minhash_similarity";
	} else if (m_head == "COVERAGE") {
		fn_name = "coverage_kernel";
		auto &mlp = metric.Cast<ListParseResult>();
		auto opts = TransformOptWithOptions(transformer, mlp.Child<OptionalParseResult>(2));
		if (opts.empty()) {
			args.emplace_back(ConstantExpression::Null());
		} else {
			args.emplace_back(MakeFnExpr("struct_pack", std::move(opts)));
		}
	} else {
		throw ParserException("SIMILARITY SCORE: unsupported metric '%s'", m_head);
	}

	return transformer.MakeResult<unique_ptr<ParsedExpression>>(MakeFnExpr(fn_name, std::move(args)));
}

arena_ptr<TransformResultValue> TransformSimilarityQuantityExpr(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	auto text_expr = transformer.Transform<unique_ptr<ParsedExpression>>(lp, 2);
	unique_ptr<ParsedExpression> lang_expr;
	unique_ptr<ParsedExpression> units_expr;

	auto &opts_opt = lp.Child<OptionalParseResult>(3);
	if (opts_opt.HasResult()) {
		bool has_lang = false;
		bool has_units = false;
		for (auto &item : opts_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &node = UnwrapNode(item.get()).Cast<ListParseResult>();
			const string head = ExtractFirstToken(node.GetChild(0));
			if (head == "LANG") {
				CheckNoDuplicateClause(has_lang, "LANG", "SIMILARITY QUANTITY");
				lang_expr = transformer.Transform<unique_ptr<ParsedExpression>>(node, 1);
			} else if (head == "UNITS") {
				CheckNoDuplicateClause(has_units, "UNITS", "SIMILARITY QUANTITY");
				units_expr = WrapUnitsSubqueryExpr(transformer.Transform<QualifiedName>(node, 1));
			}
		}
	}

	vector<FunctionArgument> args;
	args.emplace_back(std::move(text_expr));
	if (units_expr) {
		args.emplace_back(lang_expr ? std::move(lang_expr) : MakeStringListExpr({"en", "de"}));
		args.emplace_back(std::move(units_expr));
	} else if (lang_expr) {
		args.emplace_back(std::move(lang_expr));
	}
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(MakeFnExpr("parse_quantity", std::move(args)));
}

arena_ptr<TransformResultValue> TransformSimilarityNormalizeExpr(PEGTransformer &transformer,
                                                                 ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	auto val_expr = transformer.Transform<unique_ptr<ParsedExpression>>(lp, 2);
	auto unit_expr = transformer.Transform<unique_ptr<ParsedExpression>>(lp, 4);
	vector<FunctionArgument> args;
	args.emplace_back(std::move(val_expr));
	args.emplace_back(std::move(unit_expr));
	auto &units_opt = lp.Child<OptionalParseResult>(5);
	if (units_opt.HasResult()) {
		auto &up = UnwrapNode(units_opt.GetResult()).Cast<ListParseResult>();
		args.emplace_back(WrapUnitsSubqueryExpr(transformer.Transform<QualifiedName>(up, 1)));
	}
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(MakeFnExpr("normalize_quantity", std::move(args)));
}

arena_ptr<TransformResultValue> TransformSimilaritySatisfiesExpr(PEGTransformer &transformer,
                                                                 ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	// Swap order: dialect is SATISFIES <prov> FOR <req>, value_satisfies takes (req, prov, ...)
	auto prov_raw = transformer.Transform<unique_ptr<ParsedExpression>>(lp, 2);
	auto req_raw = transformer.Transform<unique_ptr<ParsedExpression>>(lp, 4);

	unique_ptr<ParsedExpression> lang_expr;
	unique_ptr<ParsedExpression> units_expr;
	auto &qopts_opt = lp.Child<OptionalParseResult>(5);
	if (qopts_opt.HasResult()) {
		bool has_lang = false;
		bool has_units = false;
		for (auto &item : qopts_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &node = UnwrapNode(item.get()).Cast<ListParseResult>();
			const string head = ExtractFirstToken(node.GetChild(0));
			if (head == "LANG") {
				CheckNoDuplicateClause(has_lang, "LANG", "SIMILARITY SATISFIES");
				lang_expr = transformer.Transform<unique_ptr<ParsedExpression>>(node, 1);
			} else if (head == "UNITS") {
				CheckNoDuplicateClause(has_units, "UNITS", "SIMILARITY SATISFIES");
				units_expr = WrapUnitsSubqueryExpr(transformer.Transform<QualifiedName>(node, 1));
			}
		}
	}

	const bool prov_lit = IsStringLiteral(*prov_raw);
	const bool req_lit = IsStringLiteral(*req_raw);
	if ((lang_expr || units_expr) && !prov_lit && !req_lit) {
		throw ParserException("SIMILARITY SATISFIES: LANG / UNITS require at least one string literal operand");
	}
	auto prov_expr = WrapQuantityIfLiteral(std::move(prov_raw), lang_expr ? lang_expr->Copy() : nullptr,
	                                       units_expr ? units_expr->Copy() : nullptr);
	auto req_expr = WrapQuantityIfLiteral(std::move(req_raw), std::move(lang_expr), std::move(units_expr));
	auto opts = TransformOptWithOptions(transformer, lp.Child<OptionalParseResult>(6));

	bool has_scale = false;
	bool has_tol = false;
	bool has_soft_band = false;
	bool has_default_bound = false;
	unique_ptr<ParsedExpression> scale_expr;
	unique_ptr<ParsedExpression> tol_expr;
	unique_ptr<ParsedExpression> soft_band_expr;
	unique_ptr<ParsedExpression> default_bound_expr;
	for (auto &o : opts) {
		const string k = StringUtil::Lower(IdStr(o.GetName()));
		if (k == "scale") {
			CheckNoDuplicateClause(has_scale, "scale", "SIMILARITY SATISFIES WITH");
			scale_expr = o.GetExpression().Copy();
		} else if (k == "tol") {
			CheckNoDuplicateClause(has_tol, "tol", "SIMILARITY SATISFIES WITH");
			tol_expr = o.GetExpression().Copy();
		} else if (k == "soft_band") {
			CheckNoDuplicateClause(has_soft_band, "soft_band", "SIMILARITY SATISFIES WITH");
			soft_band_expr = o.GetExpression().Copy();
		} else if (k == "default_bound") {
			CheckNoDuplicateClause(has_default_bound, "default_bound", "SIMILARITY SATISFIES WITH");
			default_bound_expr = o.GetExpression().Copy();
		} else {
			throw ParserException("SIMILARITY SATISFIES: unknown option '%s' (expected scale, tol, soft_band, default_bound)",
			                      IdStr(o.GetName()));
		}
	}

	vector<FunctionArgument> args;
	args.emplace_back(std::move(req_expr));
	args.emplace_back(std::move(prov_expr));
	// Canonical positional order: (req, prov[, scale[, tol, soft_band[, default_bound]]])
	if (default_bound_expr) {
		args.emplace_back(scale_expr ? std::move(scale_expr) : ConstantExpression::Null());
		args.emplace_back(tol_expr ? std::move(tol_expr) : ConstantExpression::Number("0.02"));
		args.emplace_back(soft_band_expr ? std::move(soft_band_expr) : ConstantExpression::Number("0.05"));
		args.emplace_back(std::move(default_bound_expr));
	} else if (tol_expr || soft_band_expr) {
		args.emplace_back(scale_expr ? std::move(scale_expr) : ConstantExpression::Null());
		args.emplace_back(tol_expr ? std::move(tol_expr) : ConstantExpression::Number("0.02"));
		args.emplace_back(soft_band_expr ? std::move(soft_band_expr) : ConstantExpression::Number("0.05"));
	} else if (scale_expr) {
		args.emplace_back(std::move(scale_expr));
	}
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(MakeFnExpr("value_satisfies", std::move(args)));
}

arena_ptr<TransformResultValue> TransformSimilarityCompatExpr(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	// Swap order: dialect is COMPAT <prov> FOR <req> IN <dim>, compat_score takes (dim, req, prov)
	auto prov_expr = transformer.Transform<unique_ptr<ParsedExpression>>(lp, 2);
	auto req_expr = transformer.Transform<unique_ptr<ParsedExpression>>(lp, 4);
	auto dim_expr = transformer.Transform<unique_ptr<ParsedExpression>>(lp, 6);
	vector<FunctionArgument> args;
	args.emplace_back(std::move(dim_expr));
	args.emplace_back(std::move(req_expr));
	args.emplace_back(std::move(prov_expr));
	auto &using_opt = lp.Child<OptionalParseResult>(7);
	if (using_opt.HasResult()) {
		auto &up = UnwrapNode(using_opt.GetResult()).Cast<ListParseResult>();
		args.push_back(NamedStrArg("rules_table", MakeQualifiedNameSql(transformer, up.GetChild(1))));
	}
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(MakeFnExpr("compat_score", std::move(args)));
}

arena_ptr<TransformResultValue> TransformSimilarityMinhashExpr(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	auto map_expr = transformer.Transform<unique_ptr<ParsedExpression>>(lp, 2);
	auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(lp.GetChild(3))).Cast<ListParseResult>();
	auto hashes_expr = transformer.Transform<unique_ptr<ParsedExpression>>(inner, 1);
	vector<FunctionArgument> args;
	args.emplace_back(std::move(map_expr));
	args.emplace_back(std::move(hashes_expr));
	auto &seed_opt = inner.Child<OptionalParseResult>(2);
	if (seed_opt.HasResult()) {
		auto &sp = UnwrapNode(seed_opt.GetResult()).Cast<ListParseResult>();
		args.emplace_back(transformer.Transform<unique_ptr<ParsedExpression>>(sp, 2));
	}
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(MakeFnExpr("weighted_minhash", std::move(args)));
}

arena_ptr<TransformResultValue> TransformSimilarityLshBandsExpr(PEGTransformer &transformer,
                                                                ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	auto sig_expr = transformer.Transform<unique_ptr<ParsedExpression>>(lp, 3);
	auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(lp.GetChild(4))).Cast<ListParseResult>();
	auto bands_expr = transformer.Transform<unique_ptr<ParsedExpression>>(inner, 1);
	vector<FunctionArgument> args;
	args.emplace_back(std::move(sig_expr));
	args.emplace_back(std::move(bands_expr));
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(MakeFnExpr("lsh_bands", std::move(args)));
}

arena_ptr<TransformResultValue> TransformSimilarityTreeMultisetExpr(PEGTransformer &transformer,
                                                                    ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	vector<FunctionArgument> args;
	args.emplace_back(transformer.Transform<unique_ptr<ParsedExpression>>(lp, 3));
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(MakeFnExpr("tree_multiset", std::move(args)));
}

arena_ptr<TransformResultValue> TransformSimilarityTreeFromJsonExpr(PEGTransformer &transformer,
                                                                    ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	auto json_expr = transformer.Transform<unique_ptr<ParsedExpression>>(lp, 4);
	unique_ptr<ParsedExpression> id_expr;
	unique_ptr<ParsedExpression> lang_expr;
	unique_ptr<ParsedExpression> units_expr;

	auto &opts_opt = lp.Child<OptionalParseResult>(5);
	if (opts_opt.HasResult()) {
		bool has_id = false;
		bool has_lang = false;
		bool has_units = false;
		for (auto &item : opts_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &node = UnwrapNode(item.get()).Cast<ListParseResult>();
			const string head = ExtractFirstToken(node.GetChild(0));
			if (head == "ID") {
				CheckNoDuplicateClause(has_id, "ID", "SIMILARITY TREE FROM JSON");
				id_expr = transformer.Transform<unique_ptr<ParsedExpression>>(node, 1);
			} else if (head == "LANG") {
				CheckNoDuplicateClause(has_lang, "LANG", "SIMILARITY TREE FROM JSON");
				lang_expr = transformer.Transform<unique_ptr<ParsedExpression>>(node, 1);
			} else if (head == "UNITS") {
				CheckNoDuplicateClause(has_units, "UNITS", "SIMILARITY TREE FROM JSON");
				units_expr = WrapUnitsSubqueryExpr(transformer.Transform<QualifiedName>(node, 1));
			}
		}
	}

	vector<FunctionArgument> args;
	args.emplace_back(std::move(json_expr));
	if (units_expr) {
		args.emplace_back(id_expr ? std::move(id_expr) : ConstantExpression::Null());
		args.emplace_back(lang_expr ? std::move(lang_expr) : ConstantExpression::Null());
		args.emplace_back(std::move(units_expr));
	} else if (lang_expr) {
		args.emplace_back(id_expr ? std::move(id_expr) : ConstantExpression::Null());
		args.emplace_back(std::move(lang_expr));
	} else if (id_expr) {
		args.emplace_back(std::move(id_expr));
	}
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(MakeFnExpr("tree_from_json", std::move(args)));
}

arena_ptr<TransformResultValue> TransformSimilarityComponentsExpr(PEGTransformer &transformer,
                                                                  ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	vector<FunctionArgument> args;
	args.emplace_back(transformer.Transform<unique_ptr<ParsedExpression>>(lp, 2));
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(MakeFnExpr("connected_components", std::move(args)));
}

unique_ptr<ParsedExpression> BuildSimilarityFuseExpr(PEGTransformer &transformer, ParseResult &parse_result,
                                                      bool named_weights) {
	auto &lp = parse_result.Cast<ListParseResult>();
	auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(lp.GetChild(2)));
	auto items = PEGTransformerFactory::ExtractParseResultsFromList(inner);
	unique_ptr<ParsedExpression> s_expr;
	unique_ptr<ParsedExpression> t_expr;
	unique_ptr<ParsedExpression> x_expr;
	for (auto &item : items) {
		auto &ip = UnwrapNode(item.get()).Cast<ListParseResult>();
		const string head = ExtractFirstToken(ip.GetChild(0));
		auto val = transformer.Transform<unique_ptr<ParsedExpression>>(ip, 1);
		if (head == "STRUCTURAL") {
			if (s_expr) {
				throw ParserException("SIMILARITY FUSE: duplicate STRUCTURAL embedding");
			}
			s_expr = std::move(val);
		} else if (head == "TEXTUAL") {
			if (t_expr) {
				throw ParserException("SIMILARITY FUSE: duplicate TEXTUAL embedding");
			}
			t_expr = std::move(val);
		} else if (head == "TRANSACTIONAL") {
			if (x_expr) {
				throw ParserException("SIMILARITY FUSE: duplicate TRANSACTIONAL embedding");
			}
			x_expr = std::move(val);
		}
	}
	if (!s_expr && !t_expr && !x_expr) {
		throw ParserException(
		    "SIMILARITY FUSE: requires at least one of STRUCTURAL, TEXTUAL, or TRANSACTIONAL arguments");
	}
	if (!s_expr) {
		s_expr = make_uniq<CastExpression>(LogicalType::ARRAY(LogicalType::FLOAT, 256), ConstantExpression::Null());
	}
	if (!t_expr) {
		t_expr = make_uniq<CastExpression>(LogicalType::ARRAY(LogicalType::FLOAT, 384), ConstantExpression::Null());
	}
	if (!x_expr) {
		x_expr = make_uniq<CastExpression>(LogicalType::ARRAY(LogicalType::FLOAT, 128), ConstantExpression::Null());
	}
	auto &w_inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(lp.GetChild(4)));
	auto w_items = PEGTransformerFactory::ExtractParseResultsFromList(w_inner);
	unique_ptr<ParsedExpression> ws;
	unique_ptr<ParsedExpression> wt;
	unique_ptr<ParsedExpression> wx;
	if (named_weights) {
		bool has_ws = false;
		bool has_wt = false;
		bool has_wx = false;
		for (auto &item : w_items) {
			auto &ip = UnwrapNode(item.get()).Cast<ListParseResult>();
			const string head = ExtractFirstToken(ip.GetChild(0));
			auto val = transformer.Transform<unique_ptr<ParsedExpression>>(ip, 1);
			if (head == "STRUCTURAL") {
				CheckNoDuplicateClause(has_ws, "STRUCTURAL", "SIMILARITY FUSE WEIGHTS");
				ws = std::move(val);
			} else if (head == "TEXTUAL") {
				CheckNoDuplicateClause(has_wt, "TEXTUAL", "SIMILARITY FUSE WEIGHTS");
				wt = std::move(val);
			} else if (head == "TRANSACTIONAL") {
				CheckNoDuplicateClause(has_wx, "TRANSACTIONAL", "SIMILARITY FUSE WEIGHTS");
				wx = std::move(val);
			}
		}
		if (!ws) {
			ws = ConstantExpression::Number("0.0");
		}
		if (!wt) {
			wt = ConstantExpression::Number("0.0");
		}
		if (!wx) {
			wx = ConstantExpression::Number("0.0");
		}
	} else {
		if (w_items.size() != 3) {
			throw ParserException("SIMILARITY FUSE WEIGHTS: expected 3 weights (structural, textual, transactional)");
		}
		ws = transformer.Transform<unique_ptr<ParsedExpression>>(w_items[0].get());
		wt = transformer.Transform<unique_ptr<ParsedExpression>>(w_items[1].get());
		wx = transformer.Transform<unique_ptr<ParsedExpression>>(w_items[2].get());
	}

	vector<FunctionArgument> w_pack;
	w_pack.push_back(NamedArg("structural", std::move(ws)));
	w_pack.push_back(NamedArg("textual", std::move(wt)));
	w_pack.push_back(NamedArg("transactional", std::move(wx)));

	vector<FunctionArgument> args;
	args.emplace_back(std::move(s_expr));
	args.emplace_back(std::move(t_expr));
	args.emplace_back(std::move(x_expr));
	args.emplace_back(MakeFnExpr("struct_pack", std::move(w_pack)));
	return MakeFnExpr("fuse_embeddings", std::move(args));
}

arena_ptr<TransformResultValue> TransformSimilarityFusePosExpr(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(BuildSimilarityFuseExpr(transformer, parse_result, false));
}
arena_ptr<TransformResultValue> TransformSimilarityFuseNamedExpr(PEGTransformer &transformer,
                                                                 ParseResult &parse_result) {
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(BuildSimilarityFuseExpr(transformer, parse_result, true));
}

arena_ptr<TransformResultValue> TransformSimilarityEmbedScalarExpr(PEGTransformer &transformer,
                                                                   ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	auto text_expr = transformer.Transform<unique_ptr<ParsedExpression>>(lp, 2);
	auto &using_opt = lp.Child<OptionalParseResult>(3);
	if (!using_opt.HasResult()) {
		vector<FunctionArgument> args;
		args.emplace_back(std::move(text_expr));
		return transformer.MakeResult<unique_ptr<ParsedExpression>>(MakeFnExpr("embed_text", std::move(args)));
	}
	auto &up = UnwrapNode(using_opt.GetResult()).Cast<ListParseResult>();
	auto prov_expr = transformer.Transform<unique_ptr<ParsedExpression>>(up, 1);
	unique_ptr<ParsedExpression> cfg_expr = ConstantExpression::String("");
	auto &cfg_opt = up.Child<OptionalParseResult>(2);
	if (cfg_opt.HasResult()) {
		auto &cp = UnwrapNode(cfg_opt.GetResult()).Cast<ListParseResult>();
		cfg_expr = transformer.Transform<unique_ptr<ParsedExpression>>(cp, 1);
	}
	vector<FunctionArgument> args;
	args.emplace_back(std::move(text_expr));
	args.emplace_back(std::move(prov_expr));
	args.emplace_back(std::move(cfg_expr));
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(MakeFnExpr("embedding_backend", std::move(args)));
}

arena_ptr<TransformResultValue> TransformSimilaritySemanticKeyExpr(PEGTransformer &transformer,
                                                                   ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	vector<FunctionArgument> args;
	args.emplace_back(transformer.Transform<unique_ptr<ParsedExpression>>(lp, 3));
	if (lp.Child<OptionalParseResult>(4).HasResult()) {
		args.emplace_back(ConstantExpression::Boolean(true));
	}
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(MakeFnExpr("semantic_key", std::move(args)));
}

arena_ptr<TransformResultValue> TransformSimilarityAasB64UrlExpr(PEGTransformer &transformer,
                                                                 ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	vector<FunctionArgument> args;
	args.emplace_back(transformer.Transform<unique_ptr<ParsedExpression>>(lp, 3));
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(MakeFnExpr("aas_id_b64url", std::move(args)));
}

unique_ptr<ParsedExpression> BuildAasBlobScalarCall(PEGTransformer &transformer, const string &fn_name,
                                                    ParseResult &blob_pr, OptionalParseResult &opts_opt,
                                                    bool allow_id, const char *ctx) {
	auto blob_expr = transformer.Transform<unique_ptr<ParsedExpression>>(blob_pr);
	unique_ptr<ParsedExpression> id_expr;
	unique_ptr<ParsedExpression> units_expr;
	if (opts_opt.HasResult()) {
		bool has_id = false;
		bool has_units = false;
		for (auto &item : opts_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &node = UnwrapNode(item.get()).Cast<ListParseResult>();
			const string head = ExtractFirstToken(node.GetChild(0));
			if (head == "ID") {
				if (!allow_id) {
					throw ParserException("%s: ID clause is not supported", ctx);
				}
				CheckNoDuplicateClause(has_id, "ID", ctx);
				id_expr = transformer.Transform<unique_ptr<ParsedExpression>>(node, 1);
			} else if (head == "UNITS") {
				CheckNoDuplicateClause(has_units, "UNITS", ctx);
				units_expr = WrapUnitsSubqueryExpr(transformer.Transform<QualifiedName>(node, 1));
			}
		}
	}
	vector<FunctionArgument> args;
	args.emplace_back(std::move(blob_expr));
	if (allow_id) {
		if (units_expr) {
			args.emplace_back(id_expr ? std::move(id_expr) : ConstantExpression::Null());
			args.emplace_back(std::move(units_expr));
		} else if (id_expr) {
			args.emplace_back(std::move(id_expr));
		}
	} else if (units_expr) {
		args.emplace_back(std::move(units_expr));
	}
	return MakeFnExpr(fn_name, std::move(args));
}

arena_ptr<TransformResultValue> TransformSimilarityAasParseExpr(PEGTransformer &transformer,
                                                                ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(BuildAasBlobScalarCall(
	    transformer, "aas_to_trees", lp.GetChild(3), lp.Child<OptionalParseResult>(4), true, "SIMILARITY AAS PARSE"));
}

arena_ptr<TransformResultValue> TransformSimilarityAasIssuesExpr(PEGTransformer &transformer,
                                                                 ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(BuildAasBlobScalarCall(
	    transformer, "aas_issues", lp.GetChild(4), lp.Child<OptionalParseResult>(5), true, "SIMILARITY AAS ISSUES OF"));
}

arena_ptr<TransformResultValue> TransformSimilarityAasQualityExpr(PEGTransformer &transformer,
                                                                  ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(
	    BuildAasBlobScalarCall(transformer, "aas_quality", lp.GetChild(4), lp.Child<OptionalParseResult>(5), false,
	                           "SIMILARITY AAS QUALITY OF"));
}

arena_ptr<TransformResultValue> TransformSimilarityAasHierarchyExpr(PEGTransformer &transformer,
                                                                    ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	vector<FunctionArgument> args;
	args.emplace_back(transformer.Transform<unique_ptr<ParsedExpression>>(lp, 4));
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(MakeFnExpr("aas_class_hierarchy", std::move(args)));
}

arena_ptr<TransformResultValue> TransformSimilarityAasFromTreesExpr(PEGTransformer &transformer,
                                                                    ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	vector<FunctionArgument> args;
	args.emplace_back(transformer.Transform<unique_ptr<ParsedExpression>>(lp, 4));
	auto &cat_opt = lp.Child<OptionalParseResult>(5);
	if (cat_opt.HasResult()) {
		auto &cp = UnwrapNode(cat_opt.GetResult()).Cast<ListParseResult>();
		args.emplace_back(transformer.Transform<unique_ptr<ParsedExpression>>(cp, 1));
	}
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(MakeFnExpr("trees_to_aas", std::move(args)));
}

arena_ptr<TransformResultValue> TransformSimilarityAasFromCoverageExpr(PEGTransformer &transformer,
                                                                       ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	auto exprs = TransformExprListFromParens(transformer, lp.GetChild(4));
	if (exprs.size() != 4) {
		throw ParserException("SIMILARITY AAS FROM COVERAGE: expected 4 arguments (query_id, candidate_id, coverage, rows)");
	}
	vector<FunctionArgument> args;
	for (auto &e : exprs) {
		args.emplace_back(std::move(e));
	}
	auto &prefix_opt = lp.Child<OptionalParseResult>(5);
	if (prefix_opt.HasResult()) {
		auto &pp = UnwrapNode(prefix_opt.GetResult()).Cast<ListParseResult>();
		args.emplace_back(transformer.Transform<unique_ptr<ParsedExpression>>(pp, 1));
	}
	return transformer.MakeResult<unique_ptr<ParsedExpression>>(MakeFnExpr("coverage_result_to_aas", std::move(args)));
}

//===----------------------------------------------------------------------===//
// Tier 2 Transformers — Material Search, Lifecycle & BOM (SelectAtom)
//===----------------------------------------------------------------------===//

unique_ptr<SelectStatement> BuildSimilaritySearchStmt(PEGTransformer &transformer, ParseResult &parse_result,
                                                     bool is_batch) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	const idx_t opt_idx = is_batch ? 5 : 4;

	unique_ptr<ParsedExpression> single_id;
	string batch_table;
	if (is_batch) {
		batch_table = MakeQualifiedNameSql(transformer, lp.GetChild(4));
	} else {
		single_id = transformer.Transform<unique_ptr<ParsedExpression>>(lp, 3);
	}

	bool has_in = false;
	bool has_using = false;
	bool has_top = false;
	bool has_with = false;
	string bom_table;
	bool is_wl = false;
	bool is_containment = false;
	unique_ptr<ParsedExpression> depth_expr;
	unique_ptr<ParsedExpression> k_expr = ConstantExpression::Integer(10);
	vector<FunctionArgument> opts;

	auto &opts_opt = lp.Child<OptionalParseResult>(opt_idx);
	if (opts_opt.HasResult()) {
		for (auto &item : opts_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &node = UnwrapNode(item.get()).Cast<ListParseResult>();
			const string head = ExtractFirstToken(node.GetChild(0));
			if (head == "IN") {
				CheckNoDuplicateClause(has_in, "IN", "SIMILARITY SEARCH");
				bom_table = MakeQualifiedNameSql(transformer, node.GetChild(1));
			} else if (head == "USING") {
				CheckNoDuplicateClause(has_using, "USING", "SIMILARITY SEARCH");
				auto &algo = UnwrapNode(node.GetChild(1));
				const string algo_head = ExtractFirstToken(algo);
				if (algo_head == "WL") {
					is_wl = true;
					auto &d_opt = algo.Cast<ListParseResult>().Child<OptionalParseResult>(2);
					if (d_opt.HasResult()) {
						auto &inner =
						    PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(d_opt.GetResult())).Cast<ListParseResult>();
						depth_expr = transformer.Transform<unique_ptr<ParsedExpression>>(inner, 1);
					}
				} else if (algo_head == "CONTAINMENT") {
					is_containment = true;
				}
			} else if (head == "TOP") {
				CheckNoDuplicateClause(has_top, "TOP", "SIMILARITY SEARCH");
				k_expr = transformer.Transform<unique_ptr<ParsedExpression>>(node, 1);
			} else if (head == "WITH") {
				CheckNoDuplicateClause(has_with, "WITH", "SIMILARITY SEARCH");
				auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(node.GetChild(1)));
				for (auto &op : PEGTransformerFactory::ExtractParseResultsFromList(inner)) {
					opts.push_back(transformer.Transform<FunctionArgument>(op.get()));
				}
			}
		}
	}

	vector<FunctionArgument> args;
	if (is_batch) {
		args.emplace_back(std::move(k_expr));
		args.push_back(NamedStrArg("materials_table", batch_table));
	} else {
		args.emplace_back(std::move(single_id));
		args.emplace_back(std::move(k_expr));
	}
	if (!bom_table.empty()) {
		args.push_back(NamedStrArg("bom_table", bom_table));
	}
	if (is_wl) {
		if (depth_expr) {
			args.push_back(NamedArg("iterations", std::move(depth_expr)));
		}
		AppendArgs(args, std::move(opts));
		return MakeTableFunctionSelect("find_similar_materials_wl_kernel", std::move(args), is_sql);
	}
	if (is_containment) {
		args.push_back(NamedStrArg("mode", "containment"));
	}
	AppendArgs(args, std::move(opts));
	return MakeTableFunctionSelect("find_similar_materials_jaccard", std::move(args), is_sql);
}

arena_ptr<TransformResultValue> TransformSimilaritySearchSingleExpr(PEGTransformer &transformer,
                                                                    ParseResult &parse_result) {
	return transformer.MakeResult<unique_ptr<SelectStatement>>(BuildSimilaritySearchStmt(transformer, parse_result, false));
}
arena_ptr<TransformResultValue> TransformSimilaritySearchBatchExpr(PEGTransformer &transformer,
                                                                   ParseResult &parse_result) {
	return transformer.MakeResult<unique_ptr<SelectStatement>>(BuildSimilaritySearchStmt(transformer, parse_result, true));
}

unique_ptr<SelectStatement> BuildSimilarityPredecessorsStmt(PEGTransformer &transformer, ParseResult &parse_result,
                                                           bool is_batch) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	const idx_t opt_idx = is_batch ? 6 : 5;

	vector<FunctionArgument> args;
	if (is_batch) {
		args.push_back(NamedStrArg("materials_table", MakeQualifiedNameSql(transformer, lp.GetChild(5))));
	} else {
		args.emplace_back(transformer.Transform<unique_ptr<ParsedExpression>>(lp, 4));
	}

	bool has_in = false;
	bool has_mov = false;
	bool has_with = false;
	string bom_table;
	string mov_table;
	vector<FunctionArgument> opts;
	auto &opts_opt = lp.Child<OptionalParseResult>(opt_idx);
	if (opts_opt.HasResult()) {
		for (auto &item : opts_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &node = UnwrapNode(item.get()).Cast<ListParseResult>();
			const string head = ExtractFirstToken(node.GetChild(0));
			if (head == "IN") {
				CheckNoDuplicateClause(has_in, "IN", "SIMILARITY PREDECESSORS");
				bom_table = MakeQualifiedNameSql(transformer, node.GetChild(1));
			} else if (head == "MOVEMENTS") {
				CheckNoDuplicateClause(has_mov, "MOVEMENTS", "SIMILARITY PREDECESSORS");
				mov_table = MakeQualifiedNameSql(transformer, node.GetChild(1));
			} else if (head == "WITH") {
				CheckNoDuplicateClause(has_with, "WITH", "SIMILARITY PREDECESSORS");
				auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(node.GetChild(1)));
				for (auto &op : PEGTransformerFactory::ExtractParseResultsFromList(inner)) {
					opts.push_back(transformer.Transform<FunctionArgument>(op.get()));
				}
			}
		}
	}
	if (has_in) {
		args.push_back(NamedStrArg("bom_table", bom_table));
	}
	if (has_mov) {
		args.push_back(NamedStrArg("movements_table", mov_table));
	}
	AppendArgs(args, std::move(opts));
	return MakeTableFunctionSelect("infer_predecessors", std::move(args), is_sql);
}

arena_ptr<TransformResultValue> TransformSimilarityPredecessorsSingleExpr(PEGTransformer &transformer,
                                                                          ParseResult &parse_result) {
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    BuildSimilarityPredecessorsStmt(transformer, parse_result, false));
}
arena_ptr<TransformResultValue> TransformSimilarityPredecessorsBatchExpr(PEGTransformer &transformer,
                                                                         ParseResult &parse_result) {
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    BuildSimilarityPredecessorsStmt(transformer, parse_result, true));
}

unique_ptr<SelectStatement> BuildSimilarityAnalogsStmt(PEGTransformer &transformer, ParseResult &parse_result,
                                                      bool is_batch) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	const idx_t opt_idx = is_batch ? 6 : 5;

	bool has_in = false;
	bool has_mov = false;
	bool has_top = false;
	bool has_with = false;
	string bom_table;
	string mov_table;
	unique_ptr<ParsedExpression> k_expr = ConstantExpression::Integer(5);
	vector<FunctionArgument> opts;

	auto &opts_opt = lp.Child<OptionalParseResult>(opt_idx);
	if (opts_opt.HasResult()) {
		for (auto &item : opts_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &node = UnwrapNode(item.get()).Cast<ListParseResult>();
			const string head = ExtractFirstToken(node.GetChild(0));
			if (head == "IN") {
				CheckNoDuplicateClause(has_in, "IN", "SIMILARITY ANALOGS");
				bom_table = MakeQualifiedNameSql(transformer, node.GetChild(1));
			} else if (head == "MOVEMENTS") {
				CheckNoDuplicateClause(has_mov, "MOVEMENTS", "SIMILARITY ANALOGS");
				mov_table = MakeQualifiedNameSql(transformer, node.GetChild(1));
			} else if (head == "TOP") {
				CheckNoDuplicateClause(has_top, "TOP", "SIMILARITY ANALOGS");
				k_expr = transformer.Transform<unique_ptr<ParsedExpression>>(node, 1);
			} else if (head == "WITH") {
				CheckNoDuplicateClause(has_with, "WITH", "SIMILARITY ANALOGS");
				auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(node.GetChild(1)));
				for (auto &op : PEGTransformerFactory::ExtractParseResultsFromList(inner)) {
					opts.push_back(transformer.Transform<FunctionArgument>(op.get()));
				}
			}
		}
	}

	vector<FunctionArgument> args;
	if (is_batch) {
		args.emplace_back(std::move(k_expr));
		args.push_back(NamedStrArg("materials_table", MakeQualifiedNameSql(transformer, lp.GetChild(5))));
	} else {
		args.emplace_back(transformer.Transform<unique_ptr<ParsedExpression>>(lp, 4));
		args.emplace_back(std::move(k_expr));
	}
	if (has_in) {
		args.push_back(NamedStrArg("bom_table", bom_table));
	}
	if (has_mov) {
		args.push_back(NamedStrArg("movements_table", mov_table));
	}
	AppendArgs(args, std::move(opts));
	return MakeTableFunctionSelect("cold_start_analogs", std::move(args), is_sql);
}

arena_ptr<TransformResultValue> TransformSimilarityAnalogsSingleExpr(PEGTransformer &transformer,
                                                                     ParseResult &parse_result) {
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    BuildSimilarityAnalogsStmt(transformer, parse_result, false));
}
arena_ptr<TransformResultValue> TransformSimilarityAnalogsBatchExpr(PEGTransformer &transformer,
                                                                    ParseResult &parse_result) {
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    BuildSimilarityAnalogsStmt(transformer, parse_result, true));
}

arena_ptr<TransformResultValue> TransformSimilarityBomExplodeExpr(PEGTransformer &transformer,
                                                                  ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	auto id_expr = transformer.Transform<unique_ptr<ParsedExpression>>(lp, 4);

	bool has_depth = false;
	bool has_from = false;
	bool is_1level = false;
	unique_ptr<ParsedExpression> depth_expr;
	string hdr_table;
	string comp_table;
	auto &opts_opt = lp.Child<OptionalParseResult>(5);
	if (opts_opt.HasResult()) {
		for (auto &item : opts_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &node = UnwrapNode(item.get()).Cast<ListParseResult>();
			const string head = ExtractFirstToken(node.GetChild(0));
			if (head == "DEPTH") {
				CheckNoDuplicateClause(has_depth, "DEPTH", "BOM EXPLODE");
				depth_expr = transformer.Transform<unique_ptr<ParsedExpression>>(node, 1);
				if (depth_expr->ToString() == "1") {
					is_1level = true;
				}
			} else if (head == "FROM") {
				CheckNoDuplicateClause(has_from, "FROM", "BOM EXPLODE");
				hdr_table = MakeQualifiedNameSql(transformer, node.GetChild(1));
				comp_table = MakeQualifiedNameSql(transformer, node.GetChild(3));
			}
		}
	}

	vector<FunctionArgument> args;
	args.emplace_back(std::move(id_expr));
	if (!is_1level) {
		args.emplace_back(depth_expr ? std::move(depth_expr) : ConstantExpression::Integer(10));
	}
	if (has_from) {
		args.emplace_back(ConstantExpression::String(hdr_table));
		args.emplace_back(ConstantExpression::String(comp_table));
	}
	return transformer.MakeResult<unique_ptr<SelectStatement>>(MakeTableFunctionSelect(
	    is_1level ? "bom_explosion_1level" : "bom_explosion_multilevel", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityBomWhereUsedExpr(PEGTransformer &transformer,
                                                                    ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.emplace_back(transformer.Transform<unique_ptr<ParsedExpression>>(lp, 5));
	auto &from_opt = lp.Child<OptionalParseResult>(6);
	if (from_opt.HasResult()) {
		auto &fp = UnwrapNode(from_opt.GetResult()).Cast<ListParseResult>();
		args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, fp.GetChild(1))));
		args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, fp.GetChild(3))));
	}
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("bom_where_used", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityBomCommonExpr(PEGTransformer &transformer,
                                                                 ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.emplace_back(transformer.Transform<unique_ptr<ParsedExpression>>(lp, 4));
	args.emplace_back(transformer.Transform<unique_ptr<ParsedExpression>>(lp, 6));
	auto &from_opt = lp.Child<OptionalParseResult>(7);
	if (from_opt.HasResult()) {
		auto &fp = UnwrapNode(from_opt.GetResult()).Cast<ListParseResult>();
		args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, fp.GetChild(1))));
		args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, fp.GetChild(3))));
	}
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("bom_common_components", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityBomNeighborhoodOrFingerprintExpr(PEGTransformer &transformer,
                                                                                    ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	const string verb = ExtractFirstToken(lp.GetChild(3));
	const string fn_name = (verb == "FINGERPRINT") ? "wl_fingerprint" : "bom_dfs_neighborhood";
	const char *ctx = (verb == "FINGERPRINT") ? "BOM FINGERPRINT" : "BOM NEIGHBORHOOD";
	vector<FunctionArgument> args;
	args.emplace_back(transformer.Transform<unique_ptr<ParsedExpression>>(lp, 4));

	bool has_depth = false;
	bool has_in = false;
	unique_ptr<ParsedExpression> depth_expr = ConstantExpression::Integer(3);
	string bom_table;
	auto &opts_opt = lp.Child<OptionalParseResult>(5);
	if (opts_opt.HasResult()) {
		for (auto &item : opts_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &node = UnwrapNode(item.get()).Cast<ListParseResult>();
			const string head = ExtractFirstToken(node.GetChild(0));
			if (head == "DEPTH") {
				CheckNoDuplicateClause(has_depth, "DEPTH", ctx);
				depth_expr = transformer.Transform<unique_ptr<ParsedExpression>>(node, 1);
			} else if (head == "IN") {
				CheckNoDuplicateClause(has_in, "IN", ctx);
				bom_table = MakeQualifiedNameSql(transformer, node.GetChild(1));
			}
		}
	}
	args.emplace_back(std::move(depth_expr));
	if (has_in) {
		args.emplace_back(ConstantExpression::String(bom_table));
	} else if (verb == "FINGERPRINT") {
		// wl_fingerprint(root, iters, bom_table) requires all 3 positional args.
		args.emplace_back(ConstantExpression::String("bom_items"));
	}
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect(fn_name, std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityBomComponentsExpr(PEGTransformer &transformer,
                                                                     ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	auto &from_opt = lp.Child<OptionalParseResult>(4);
	if (from_opt.HasResult()) {
		args.emplace_back(ConstantExpression::String(
		    MakeQualifiedNameSql(transformer, UnwrapNode(from_opt.GetResult()).Cast<ListParseResult>().GetChild(1))));
	}
	auto &for_opt = lp.Child<OptionalParseResult>(5);
	if (for_opt.HasResult()) {
		if (!from_opt.HasResult()) {
			args.emplace_back(ConstantExpression::String("bom_items"));
		}
		auto ids = TransformExprListFromParens(transformer, UnwrapNode(for_opt.GetResult()).Cast<ListParseResult>().GetChild(1));
		args.emplace_back(MakeListFromExpressions(std::move(ids)));
	}
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("aggregate_material_components", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityBomGraphExpr(PEGTransformer &transformer,
                                                                ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	auto &src_opt = lp.Child<OptionalParseResult>(4);
	if (src_opt.HasResult()) {
		args.push_back(NamedArg(
		    "source_system",
		    transformer.Transform<unique_ptr<ParsedExpression>>(UnwrapNode(src_opt.GetResult()).Cast<ListParseResult>(), 1)));
	}
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("create_bom_property_graph", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityBomConvertToItemsExpr(PEGTransformer &transformer,
                                                                         ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, lp.GetChild(4))));
	args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, lp.GetChild(6))));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("bom_to_items", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityBomConvertItemsExpr(PEGTransformer &transformer,
                                                                       ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	const string items_tbl = MakeQualifiedNameSql(transformer, lp.GetChild(4));
	const string target = ExtractFirstToken(lp.GetChild(6));
	string fn_name;
	if (target == "MATERIALS") {
		fn_name = "items_to_materials";
	} else if (target == "HEADER") {
		fn_name = "items_to_bom_header";
	} else if (target == "COMPONENTS") {
		fn_name = "items_to_bom_component";
	} else {
		throw ParserException("BOM CONVERT: unsupported target '%s'", target);
	}
	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(items_tbl));
	auto &src_opt = lp.Child<OptionalParseResult>(7);
	if (src_opt.HasResult()) {
		if (target == "COMPONENTS") {
			throw ParserException("BOM CONVERT ... TO COMPONENTS does not accept a SOURCE clause");
		}
		args.emplace_back(transformer.Transform<unique_ptr<ParsedExpression>>(
		    UnwrapNode(src_opt.GetResult()).Cast<ListParseResult>(), 1));
	}
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect(fn_name, std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityMovementsAtomExpr(PEGTransformer &transformer,
                                                                     ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, lp.GetChild(4))));

	bool has_win = false;
	bool has_min = false;
	unique_ptr<ParsedExpression> win_expr;
	unique_ptr<ParsedExpression> min_expr;
	auto &opts_opt = lp.Child<OptionalParseResult>(5);
	if (opts_opt.HasResult()) {
		for (auto &item : opts_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &node = UnwrapNode(item.get()).Cast<ListParseResult>();
			const string head = ExtractFirstToken(node.GetChild(0));
			if (head == "WINDOW") {
				CheckNoDuplicateClause(has_win, "WINDOW", "SIMILARITY MOVEMENTS");
				win_expr = transformer.Transform<unique_ptr<ParsedExpression>>(node, 1);
			} else if (head == "MIN") {
				CheckNoDuplicateClause(has_min, "MIN QUANTITY", "SIMILARITY MOVEMENTS");
				min_expr = transformer.Transform<unique_ptr<ParsedExpression>>(node, 2);
			}
		}
	}
	if (has_win || has_min) {
		args.emplace_back(win_expr ? std::move(win_expr) : ConstantExpression::Integer(365));
		if (min_expr) {
			args.emplace_back(std::move(min_expr));
		}
	}
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("filter_recent_movements", std::move(args), is_sql));
}

//===----------------------------------------------------------------------===//
// Tier 3 Transformers — Coverage Matching & Property Trees (SelectAtom)
//===----------------------------------------------------------------------===//

arena_ptr<TransformResultValue> TransformSimilarityCoverEntityOrFeaturesExpr(PEGTransformer &transformer,
                                                                             ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	const string kind = ExtractFirstToken(lp.GetChild(3));
	const bool is_features = (kind == "FEATURES");
	auto q_expr = transformer.Transform<unique_ptr<ParsedExpression>>(lp, 4);
	const string feat_table = MakeQualifiedNameSql(transformer, lp.GetChild(6));
	auto mapping = ParseEntityColMapping(transformer, lp.Child<OptionalParseResult>(7));

	string mode;
	unique_ptr<ParsedExpression> alpha;
	unique_ptr<ParsedExpression> beta;
	auto &using_opt = lp.Child<OptionalParseResult>(8);
	if (using_opt.HasResult()) {
		auto &u_node = UnwrapNode(using_opt.GetResult()).Cast<ListParseResult>();
		auto &m_node = UnwrapNode(u_node.GetChild(1));
		const string m_head = ExtractFirstToken(m_node);
		if (m_head == "CONTAINMENT") {
			mode = "containment";
		} else if (m_head == "JACCARD") {
			mode = "jaccard";
		} else if (m_head == "TVERSKY") {
			mode = "tversky";
			auto &tv_opt = m_node.Cast<ListParseResult>().Child<OptionalParseResult>(1);
			if (tv_opt.HasResult()) {
				ParseTverskyParams(transformer, tv_opt.GetResult(), alpha, beta, "COVER USING TVERSKY");
			}
		}
	}

	unique_ptr<ParsedExpression> k_expr = ConstantExpression::Integer(20);
	auto &top_opt = lp.Child<OptionalParseResult>(9);
	if (top_opt.HasResult()) {
		k_expr = transformer.Transform<unique_ptr<ParsedExpression>>(
		    UnwrapNode(top_opt.GetResult()).Cast<ListParseResult>(), 1);
	}

	vector<FunctionArgument> args;
	args.emplace_back(std::move(q_expr));
	args.emplace_back(std::move(k_expr));
	args.push_back(NamedStrArg("feature_table", feat_table));
	ApplyColMappingArgs(args, mapping);
	if (!mode.empty()) {
		args.push_back(NamedStrArg("mode", mode));
	}
	if (alpha) {
		args.push_back(NamedArg("alpha", std::move(alpha)));
	}
	if (beta) {
		args.push_back(NamedArg("beta", std::move(beta)));
	}
	AppendArgs(args, TransformOptWithOptions(transformer, lp.Child<OptionalParseResult>(10)));

	return transformer.MakeResult<unique_ptr<SelectStatement>>(MakeTableFunctionSelect(
	    is_features ? "find_covering_entities_for" : "find_covering_entities", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityCoverLshExpr(PEGTransformer &transformer,
                                                                ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	const string q_table = MakeQualifiedNameSql(transformer, lp.GetChild(4));
	const string idx_table = MakeQualifiedNameSql(transformer, lp.GetChild(7));

	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(q_table));
	args.emplace_back(ConstantExpression::String(idx_table));

	bool has_bands = false;
	bool has_using = false;
	bool has_top = false;
	string bands_table;
	string mode;
	unique_ptr<ParsedExpression> threshold;
	unique_ptr<ParsedExpression> k_expr;

	auto &opts_opt = lp.Child<OptionalParseResult>(8);
	if (opts_opt.HasResult()) {
		for (auto &item : opts_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &node = UnwrapNode(item.get());
			const string head = ExtractFirstToken(node);
			if (head == "USING") {
				CheckNoDuplicateClause(has_using, "USING", "COVER FROM ... IN INDEX");
				auto &up = node.Cast<ListParseResult>();
				mode = (ExtractFirstToken(up.GetChild(2)) == "JACCARD") ? "jaccard" : "containment";
				auto &th_opt = up.Child<OptionalParseResult>(3);
				if (th_opt.HasResult()) {
					auto &inner =
					    PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(th_opt.GetResult())).Cast<ListParseResult>();
					threshold = transformer.Transform<unique_ptr<ParsedExpression>>(inner, 1);
				}
			} else if (head == "TOP") {
				CheckNoDuplicateClause(has_top, "TOP", "COVER FROM ... IN INDEX");
				k_expr = transformer.Transform<unique_ptr<ParsedExpression>>(node.Cast<ListParseResult>(), 1);
			} else if (head == "(") {
				CheckNoDuplicateClause(has_bands, "BANDS", "COVER FROM ... IN INDEX");
				auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(node)).Cast<ListParseResult>();
				bands_table = MakeQualifiedNameSql(transformer, inner.GetChild(1));
			} else {
				throw ParserException("COVER FROM ... IN INDEX: unexpected clause '%s'", head);
			}
		}
	}

	if (k_expr) {
		args.push_back(NamedArg("k", std::move(k_expr)));
	}
	if (!mode.empty()) {
		args.push_back(NamedStrArg("mode", mode));
	}
	if (threshold) {
		args.push_back(NamedArg("threshold", std::move(threshold)));
	}
	if (!bands_table.empty()) {
		args.push_back(NamedStrArg("bands_table", bands_table));
	}
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("find_covering_entities_lsh", std::move(args), is_sql));
}

unique_ptr<SelectStatement> BuildCoverTreesOrGapsStmt(PEGTransformer &transformer, bool is_sql, bool is_gaps_verb,
                                                      unique_ptr<ParsedExpression> query_expr,
                                                      OptionalParseResult &clauses_opt) {
	const char *ctx = is_gaps_verb ? "SIMILARITY GAPS" : "COVER TREES";

	bool has_from = false;
	bool has_against = false;
	bool has_candidates = false;
	bool has_index = false;
	bool has_overrides = false;
	bool has_labels = false;
	bool has_catalogue = false;
	bool has_rules = false;
	bool has_hierarchy = false;
	bool has_using = false;
	bool has_top = false;
	bool has_with = false;
	bool full_trace = false;

	TreeTableClause from_spec;
	TreeTableClause against_spec;
	unique_ptr<ParsedExpression> candidates_expr;
	string index_table;
	string overrides_table;
	string label_table;
	string labels_mode;
	string catalogue_table;
	string rules_table;
	string hierarchy_table;
	unique_ptr<ParsedExpression> gen_credit;
	string using_mode = is_gaps_verb ? "GAPS" : "KERNEL";
	unique_ptr<ParsedExpression> top_k;
	vector<FunctionArgument> with_opts;

	if (clauses_opt.HasResult()) {
		for (auto &item : clauses_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &node = UnwrapNode(item.get());
			const string head = ExtractFirstToken(node);
			auto &cp = node.Cast<ListParseResult>();
			if (head == "FROM") {
				CheckNoDuplicateClause(has_from, "FROM", ctx);
				from_spec = ParseTreeTableClause(transformer, cp, 1, 2, ctx);
			} else if (head == "AGAINST") {
				CheckNoDuplicateClause(has_against, "AGAINST", ctx);
				against_spec = ParseTreeTableClause(transformer, cp, 1, 2, ctx);
			} else if (head == "CANDIDATES") {
				CheckNoDuplicateClause(has_candidates, "CANDIDATES", ctx);
				candidates_expr = MakeListFromExpressions(TransformExprListFromParens(transformer, cp.GetChild(1)));
			} else if (head == "INDEX") {
				CheckNoDuplicateClause(has_index, "INDEX", ctx);
				index_table = MakeQualifiedNameSql(transformer, cp.GetChild(1));
			} else if (head == "OVERRIDES") {
				CheckNoDuplicateClause(has_overrides, "OVERRIDES", ctx);
				overrides_table = MakeQualifiedNameSql(transformer, cp.GetChild(1));
			} else if (head == "LABELS") {
				CheckNoDuplicateClause(has_labels, "LABELS", ctx);
				label_table = MakeQualifiedNameSql(transformer, cp.GetChild(1));
				auto &mode_opt = cp.Child<OptionalParseResult>(2);
				if (mode_opt.HasResult()) {
					labels_mode = StringUtil::Lower(ExtractFirstToken(mode_opt.GetResult()));
				}
			} else if (head == "CATALOGUE") {
				CheckNoDuplicateClause(has_catalogue, "CATALOGUE", ctx);
				catalogue_table = MakeQualifiedNameSql(transformer, cp.GetChild(1));
			} else if (head == "RULES") {
				CheckNoDuplicateClause(has_rules, "RULES", ctx);
				rules_table = MakeQualifiedNameSql(transformer, cp.GetChild(1));
			} else if (head == "HIERARCHY") {
				CheckNoDuplicateClause(has_hierarchy, "HIERARCHY", ctx);
				hierarchy_table = MakeQualifiedNameSql(transformer, cp.GetChild(1));
				auto &cred_opt = cp.Child<OptionalParseResult>(2);
				if (cred_opt.HasResult()) {
					auto &inner =
					    PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(cred_opt.GetResult())).Cast<ListParseResult>();
					gen_credit = transformer.Transform<unique_ptr<ParsedExpression>>(inner, 1);
				}
			} else if (head == "USING") {
				CheckNoDuplicateClause(has_using, "USING", ctx);
				using_mode = ExtractFirstToken(cp.GetChild(1));
			} else if (head == "TOP") {
				CheckNoDuplicateClause(has_top, "TOP", ctx);
				top_k = transformer.Transform<unique_ptr<ParsedExpression>>(cp, 1);
			} else if (head == "WITH") {
				CheckNoDuplicateClause(has_with, "WITH", ctx);
				auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(cp.GetChild(1)));
				for (auto &op : PEGTransformerFactory::ExtractParseResultsFromList(inner)) {
					with_opts.push_back(transformer.Transform<FunctionArgument>(op.get()));
				}
			} else if (head == "FULL") {
				CheckNoDuplicateClause(full_trace, "FULL TRACE", ctx);
			} else {
				throw ParserException("%s: unexpected clause '%s'", ctx, head);
			}
		}
	}

	if (is_gaps_verb && has_using) {
		throw ParserException("SIMILARITY GAPS: USING clause is not allowed (use FULL TRACE for all trace rows)");
	}
	if (!is_gaps_verb && full_trace && (using_mode == "RECALL" || using_mode == "KERNEL")) {
		throw ParserException("COVER TREES: FULL TRACE is only valid with USING GAPS or USING TRACE");
	}
	if (from_spec.has_index) {
		throw ParserException("%s: INDEX is only valid on AGAINST, not FROM", ctx);
	}
	if (against_spec.has_index && has_index) {
		throw ParserException("%s: duplicate INDEX clause (specified both standalone and in AGAINST)", ctx);
	}

	const bool is_recall = (using_mode == "RECALL");
	if (is_recall) {
		if (from_spec.has_attrs || from_spec.no_attrs || against_spec.has_attrs || against_spec.no_attrs) {
			throw ParserException("COVER TREES USING RECALL does not accept ATTRS / NO ATTRS");
		}
		if (has_catalogue) {
			throw ParserException("COVER TREES USING RECALL does not accept CATALOGUE");
		}
		if (has_rules) {
			throw ParserException("COVER TREES USING RECALL does not accept RULES");
		}
		if (has_hierarchy) {
			throw ParserException("COVER TREES USING RECALL does not accept HIERARCHY");
		}
		if (!labels_mode.empty()) {
			throw ParserException("COVER TREES USING RECALL does not accept LABELS SOFT / HARD");
		}
	}
	const bool is_trace = (using_mode == "TRACE") || ((is_gaps_verb || using_mode == "GAPS") && full_trace);
	const bool filter_gaps = (using_mode == "GAPS" && !full_trace);
	string fn_name = "tree_coverage";
	if (is_recall) {
		fn_name = "coverage_recall";
	} else if (is_trace || filter_gaps) {
		fn_name = "tree_coverage_trace";
	}

	vector<FunctionArgument> args;
	args.emplace_back(std::move(query_expr));
	if (candidates_expr) {
		args.push_back(NamedArg("candidates", std::move(candidates_expr)));
	}
	if (top_k) {
		args.push_back(NamedArg("k", std::move(top_k)));
	}
	if (has_from) {
		args.push_back(NamedStrArg("nodes_table", from_spec.nodes_table));
		if (!is_recall) {
			if (from_spec.no_attrs) {
				args.push_back(NamedNullArg("attrs_table"));
			} else if (from_spec.has_attrs) {
				args.push_back(NamedStrArg("attrs_table", from_spec.attrs_table));
			}
		}
	}
	if (has_against) {
		args.push_back(NamedStrArg("candidate_nodes_table", against_spec.nodes_table));
		if (!is_recall) {
			if (against_spec.no_attrs) {
				args.push_back(NamedNullArg("candidate_attrs_table"));
			} else if (against_spec.has_attrs) {
				args.push_back(NamedStrArg("candidate_attrs_table", against_spec.attrs_table));
			}
		}
		if (against_spec.has_index && !has_index) {
			index_table = against_spec.index_table;
			has_index = true;
		}
	}
	if (has_index) {
		args.push_back(NamedStrArg("candidate_multiset_table", index_table));
	}
	if (has_overrides) {
		args.push_back(NamedStrArg("overrides_table", overrides_table));
	}
	if (has_labels) {
		args.push_back(NamedStrArg("label_table", label_table));
		if (!is_recall && !labels_mode.empty()) {
			args.push_back(NamedStrArg("labels", labels_mode));
		}
	}
	if (!is_recall) {
		if (has_catalogue) {
			args.push_back(NamedStrArg("default_bounds", "catalogue"));
			args.push_back(NamedStrArg("templates_table", catalogue_table));
		}
		if (has_rules) {
			args.push_back(NamedStrArg("rules_table", rules_table));
		}
		if (has_hierarchy) {
			args.push_back(NamedStrArg("class_hierarchy", hierarchy_table));
			if (gen_credit) {
				args.push_back(NamedArg("generalization_credit", std::move(gen_credit)));
			}
		}
	}
	AppendArgs(args, std::move(with_opts));

	// Smart lowering #1: auto-filter failing attributes on SIMILARITY GAPS / USING GAPS
	const string gap_where = filter_gaps ? "is_gap AND (value_score IS DISTINCT FROM 1 OR count_available < count_needed)" : "";
	return MakeTableFunctionSelect(fn_name, std::move(args), is_sql, gap_where);
}

arena_ptr<TransformResultValue> TransformSimilarityCoverTreesSingleExpr(PEGTransformer &transformer,
                                                                        ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	auto q_expr = transformer.Transform<unique_ptr<ParsedExpression>>(lp, 4);
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    BuildCoverTreesOrGapsStmt(transformer, is_sql, false, std::move(q_expr), lp.Child<OptionalParseResult>(5)));
}
arena_ptr<TransformResultValue> TransformSimilarityCoverTreesListExpr(PEGTransformer &transformer,
                                                                      ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	auto q_expr = MakeListFromExpressions(TransformExprListFromParens(transformer, lp.GetChild(4)));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    BuildCoverTreesOrGapsStmt(transformer, is_sql, false, std::move(q_expr), lp.Child<OptionalParseResult>(5)));
}

arena_ptr<TransformResultValue> TransformSimilarityGapsSingleExpr(PEGTransformer &transformer,
                                                                  ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	auto q_expr = transformer.Transform<unique_ptr<ParsedExpression>>(lp, 3);
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    BuildCoverTreesOrGapsStmt(transformer, is_sql, true, std::move(q_expr), lp.Child<OptionalParseResult>(4)));
}
arena_ptr<TransformResultValue> TransformSimilarityGapsListExpr(PEGTransformer &transformer,
                                                                ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	auto q_expr = MakeListFromExpressions(TransformExprListFromParens(transformer, lp.GetChild(3)));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    BuildCoverTreesOrGapsStmt(transformer, is_sql, true, std::move(q_expr), lp.Child<OptionalParseResult>(4)));
}

// Smart lowering #3 helper: shared projection wrapper for AS NODES / AS ATTRIBUTES / AS RAW
unique_ptr<SelectStatement> BuildTreeProjectionSql(const string &call_sql, const string &from_sql,
                                                   const string &as_mode, bool is_sql) {
	string sql;
	if (as_mode == "RAW") {
		sql = "SELECT " + call_sql + " AS trees FROM " + from_sql;
	} else if (as_mode == "ATTRIBUTES") {
		sql = "SELECT unnest(n.attributes, recursive := true) FROM (SELECT unnest(" + call_sql + ") AS n FROM " +
		      from_sql + ")";
	} else {
		sql = "SELECT n.* EXCLUDE (attributes) FROM (SELECT unnest(" + call_sql + ") AS n FROM " + from_sql + ")";
	}
	return MaybeWrapSql(ParseStandardSelect(sql), is_sql);
}

unique_ptr<SelectStatement> BuildSimilarityTreesFromJsonStmt(PEGTransformer &transformer, ParseResult &parse_result,
                                                             bool is_glob) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	string tbl_sql;
	string col_sql;
	if (is_glob) {
		const string glob = transformer.Transform<string>(lp, 5);
		tbl_sql = "read_text(" + QuoteLiteral(glob) + ")";
		col_sql = "content";
	} else {
		string tbl_str;
		string col_str;
		SplitTableColRef(transformer, lp.GetChild(5), tbl_str, tbl_sql, col_str, col_sql, "SIMILARITY TREES FROM JSON");
	}

	string id_sql;
	string lang_sql;
	string units_sql;
	auto &opts_opt = lp.Child<OptionalParseResult>(6);
	if (opts_opt.HasResult()) {
		bool has_id = false;
		bool has_lang = false;
		bool has_units = false;
		for (auto &item : opts_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &node = UnwrapNode(item.get()).Cast<ListParseResult>();
			const string head = ExtractFirstToken(node.GetChild(0));
			if (head == "ID") {
				CheckNoDuplicateClause(has_id, "ID", "SIMILARITY TREES FROM JSON");
				id_sql = transformer.Transform<unique_ptr<ParsedExpression>>(node, 1)->ToString();
			} else if (head == "LANG") {
				CheckNoDuplicateClause(has_lang, "LANG", "SIMILARITY TREES FROM JSON");
				lang_sql = transformer.Transform<unique_ptr<ParsedExpression>>(node, 1)->ToString();
			} else if (head == "UNITS") {
				CheckNoDuplicateClause(has_units, "UNITS", "SIMILARITY TREES FROM JSON");
				units_sql = WrapUnitsSubquerySql(transformer.Transform<QualifiedName>(node, 1));
			}
		}
	}
	string as_mode = "NODES";
	auto &as_opt = lp.Child<OptionalParseResult>(7);
	if (as_opt.HasResult()) {
		as_mode = ExtractFirstToken(UnwrapNode(as_opt.GetResult()).Cast<ListParseResult>().GetChild(1));
	}

	string call_sql = "tree_from_json(" + col_sql;
	if (!units_sql.empty()) {
		call_sql += ", " + (id_sql.empty() ? "NULL" : id_sql);
		call_sql += ", " + (lang_sql.empty() ? "NULL" : lang_sql);
		call_sql += ", " + units_sql;
	} else if (!lang_sql.empty()) {
		call_sql += ", " + (id_sql.empty() ? "NULL" : id_sql);
		call_sql += ", " + lang_sql;
	} else if (!id_sql.empty()) {
		call_sql += ", " + id_sql;
	}
	call_sql += ")";
	return BuildTreeProjectionSql(call_sql, tbl_sql, as_mode, is_sql);
}

arena_ptr<TransformResultValue> TransformSimilarityTreesFromJsonTableExpr(PEGTransformer &transformer,
                                                                          ParseResult &parse_result) {
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    BuildSimilarityTreesFromJsonStmt(transformer, parse_result, false));
}
arena_ptr<TransformResultValue> TransformSimilarityTreesFromJsonGlobExpr(PEGTransformer &transformer,
                                                                         ParseResult &parse_result) {
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    BuildSimilarityTreesFromJsonStmt(transformer, parse_result, true));
}

arena_ptr<TransformResultValue> TransformSimilarityTreesInspectExpr(PEGTransformer &transformer,
                                                                    ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	const string verb = ExtractFirstToken(lp.GetChild(3));
	string fn_name;
	bool allow_attrs = true;
	if (verb == "VALIDATE") {
		fn_name = "validate_trees";
	} else if (verb == "ANCHORS") {
		fn_name = "tree_anchors";
	} else {
		fn_name = "tree_class_multiset";
		allow_attrs = false;
	}

	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, lp.GetChild(4))));

	auto &attrs_opt = lp.Child<OptionalParseResult>(5);
	if (attrs_opt.HasResult()) {
		if (!allow_attrs) {
			throw ParserException("SIMILARITY TREES MULTISET does not accept an ATTRS clause");
		}
		auto &inner =
		    PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(attrs_opt.GetResult())).Cast<ListParseResult>();
		args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, inner.GetChild(1))));
	}
	auto &for_opt = lp.Child<OptionalParseResult>(6);
	if (for_opt.HasResult()) {
		auto ids = TransformExprListFromParens(transformer, UnwrapNode(for_opt.GetResult()).Cast<ListParseResult>().GetChild(1));
		args.push_back(NamedArg("tree_ids", MakeListFromExpressions(std::move(ids))));
	}
	AppendArgs(args, TransformOptWithOptions(transformer, lp.Child<OptionalParseResult>(7)));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect(fn_name, std::move(args), is_sql));
}

//===----------------------------------------------------------------------===//
// Tier 4 Transformers — Classification & Vocabulary Review (SelectAtom)
//===----------------------------------------------------------------------===//

arena_ptr<TransformResultValue> TransformSimilarityClassifyAtomExpr(PEGTransformer &transformer,
                                                                    ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.push_back(NamedStrArg("items_table", MakeQualifiedNameSql(transformer, lp.GetChild(3))));
	args.push_back(NamedStrArg("catalogue_table", MakeQualifiedNameSql(transformer, lp.GetChild(6))));
	bool has_using = false;
	bool has_top = false;
	bool has_with = false;
	string mode;
	unique_ptr<ParsedExpression> top_expr;
	vector<FunctionArgument> with_opts;

	auto &opts_opt = lp.Child<OptionalParseResult>(7);
	if (opts_opt.HasResult()) {
		for (auto &item : opts_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &node = UnwrapNode(item.get()).Cast<ListParseResult>();
			const string head = ExtractFirstToken(node.GetChild(0));
			if (head == "USING") {
				CheckNoDuplicateClause(has_using, "USING", "SIMILARITY CLASSIFY");
				mode = (ExtractFirstToken(node.GetChild(1)) == "LATE") ? "late_interaction" : "centroid";
			} else if (head == "TOP") {
				CheckNoDuplicateClause(has_top, "TOP", "SIMILARITY CLASSIFY");
				top_expr = transformer.Transform<unique_ptr<ParsedExpression>>(node, 1);
			} else if (head == "WITH") {
				CheckNoDuplicateClause(has_with, "WITH", "SIMILARITY CLASSIFY");
				auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(node.GetChild(1)));
				for (auto &op : PEGTransformerFactory::ExtractParseResultsFromList(inner)) {
					with_opts.push_back(transformer.Transform<FunctionArgument>(op.get()));
				}
			} else {
				throw ParserException("SIMILARITY CLASSIFY: unexpected clause '%s'", head);
			}
		}
	}

	if (!mode.empty()) {
		args.push_back(NamedStrArg("mode", mode));
	}
	if (top_expr) {
		args.push_back(NamedArg("top", std::move(top_expr)));
	}
	AppendArgs(args, std::move(with_opts));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("classify_to_catalogue", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityFloorAtomExpr(PEGTransformer &transformer,
                                                                 ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	string tbl_str;
	string tbl_sql;
	string col_str;
	string col_sql;
	SplitTableColRef(transformer, lp.GetChild(4), tbl_str, tbl_sql, col_str, col_sql, "SIMILARITY FLOOR ON");

	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(tbl_str));
	args.emplace_back(ConstantExpression::String(col_str));
	AppendArgs(args, TransformOptWithOptions(transformer, lp.Child<OptionalParseResult>(5)));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("cosine_floor", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityReviewQueueExpr(PEGTransformer &transformer,
                                                                   ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.push_back(NamedStrArg("trees_table", MakeQualifiedNameSql(transformer, lp.GetChild(5))));
	args.push_back(NamedStrArg("decisions", MakeQualifiedNameSql(transformer, lp.GetChild(7))));
	auto &ovr_opt = lp.Child<OptionalParseResult>(8);
	if (ovr_opt.HasResult()) {
		args.push_back(NamedStrArg(
		    "overrides_table",
		    MakeQualifiedNameSql(transformer, UnwrapNode(ovr_opt.GetResult()).Cast<ListParseResult>().GetChild(1))));
	}
	AppendArgs(args, TransformOptWithOptions(transformer, lp.Child<OptionalParseResult>(9)));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("vocabulary_review_queue", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityReviewApplyExpr(PEGTransformer &transformer,
                                                                   ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, lp.GetChild(4))));
	auto &target_opt = lp.Child<OptionalParseResult>(5);
	if (target_opt.HasResult()) {
		auto &node = UnwrapNode(target_opt.GetResult());
		if (ExtractFirstToken(node) == "FRESH") {
			args.push_back(NamedNullArg("overrides_table"));
		} else {
			args.push_back(
			    NamedStrArg("overrides_table", MakeQualifiedNameSql(transformer, node.Cast<ListParseResult>().GetChild(1))));
		}
	}
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("apply_vocabulary_review", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityReviewUncertainExpr(PEGTransformer &transformer,
                                                                       ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.push_back(NamedStrArg("decisions", MakeQualifiedNameSql(transformer, lp.GetChild(4))));

	auto &opts_opt = lp.Child<OptionalParseResult>(5);
	if (opts_opt.HasResult()) {
		bool has_cut = false;
		bool has_texts = false;
		bool has_cat = false;
		bool has_top = false;
		for (auto &item : opts_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &node = UnwrapNode(item.get()).Cast<ListParseResult>();
			const string head = ExtractFirstToken(node.GetChild(0));
			if (head == "THRESHOLD") {
				CheckNoDuplicateClause(has_cut, "THRESHOLD / SHARE", "SIMILARITY REVIEW UNCERTAIN");
				args.push_back(NamedArg("threshold", transformer.Transform<unique_ptr<ParsedExpression>>(node, 1)));
			} else if (head == "SHARE") {
				CheckNoDuplicateClause(has_cut, "THRESHOLD / SHARE", "SIMILARITY REVIEW UNCERTAIN");
				args.push_back(NamedArg("share", transformer.Transform<unique_ptr<ParsedExpression>>(node, 1)));
			} else if (head == "TEXTS") {
				CheckNoDuplicateClause(has_texts, "TEXTS", "SIMILARITY REVIEW UNCERTAIN");
				args.push_back(NamedStrArg("texts_table", MakeQualifiedNameSql(transformer, node.GetChild(1))));
			} else if (head == "CATALOGUE") {
				CheckNoDuplicateClause(has_cat, "CATALOGUE", "SIMILARITY REVIEW UNCERTAIN");
				args.push_back(NamedStrArg("catalogue_table", MakeQualifiedNameSql(transformer, node.GetChild(1))));
			} else if (head == "TOP") {
				CheckNoDuplicateClause(has_top, "TOP", "SIMILARITY REVIEW UNCERTAIN");
				args.push_back(NamedArg("top", transformer.Transform<unique_ptr<ParsedExpression>>(node, 1)));
			}
		}
	}
	AppendArgs(args, TransformOptWithOptions(transformer, lp.Child<OptionalParseResult>(6)));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("uncertain_decisions", std::move(args), is_sql));
}

//===----------------------------------------------------------------------===//
// Tier 5 Transformers — Evaluation, Fit, LSH Index & Clustering (SelectAtom)
//===----------------------------------------------------------------------===//

arena_ptr<TransformResultValue> TransformSimilarityEvalRankingExpr(PEGTransformer &transformer,
                                                                   ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, lp.GetChild(4))));
	args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, lp.GetChild(6))));
	auto &atk_opt = lp.Child<OptionalParseResult>(7);
	if (atk_opt.HasResult()) {
		auto &ap = UnwrapNode(atk_opt.GetResult()).Cast<ListParseResult>();
		args.push_back(NamedArg("k", MakeListFromExpressions(TransformExprListFromParens(transformer, ap.GetChild(2)))));
	}
	AppendArgs(args, TransformOptWithOptions(transformer, lp.Child<OptionalParseResult>(8)));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("eval_ranking", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityEvalCalibrationExpr(PEGTransformer &transformer,
                                                                       ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, lp.GetChild(4))));
	args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, lp.GetChild(6))));
	AppendArgs(args, TransformOptWithOptions(transformer, lp.Child<OptionalParseResult>(7)));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("eval_calibration", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityEvalThresholdExpr(PEGTransformer &transformer,
                                                                     ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, lp.GetChild(4))));
	args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, lp.GetChild(6))));

	bool has_prec = false;
	bool has_good = false;
	bool has_with = false;
	vector<FunctionArgument> with_opts;
	auto &opts_opt = lp.Child<OptionalParseResult>(7);
	if (opts_opt.HasResult()) {
		for (auto &item : opts_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &node = UnwrapNode(item.get()).Cast<ListParseResult>();
			const string head = ExtractFirstToken(node.GetChild(0));
			if (head == "PRECISION") {
				CheckNoDuplicateClause(has_prec, "PRECISION", "SIMILARITY EVALUATE THRESHOLD");
				args.push_back(NamedArg("target_precision", transformer.Transform<unique_ptr<ParsedExpression>>(node, 1)));
			} else if (head == "GOOD") {
				CheckNoDuplicateClause(has_good, "GOOD", "SIMILARITY EVALUATE THRESHOLD");
				args.push_back(NamedArg("good", transformer.Transform<unique_ptr<ParsedExpression>>(node, 1)));
			} else if (head == "WITH") {
				CheckNoDuplicateClause(has_with, "WITH", "SIMILARITY EVALUATE THRESHOLD");
				auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(node.GetChild(1)));
				for (auto &op : PEGTransformerFactory::ExtractParseResultsFromList(inner)) {
					with_opts.push_back(transformer.Transform<FunctionArgument>(op.get()));
				}
			}
		}
	}
	AppendArgs(args, std::move(with_opts));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("threshold_at_precision", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityEvalBootstrapExpr(PEGTransformer &transformer,
                                                                     ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, lp.GetChild(4))));
	args.emplace_back(ConstantExpression::String(FormatIdentifierSegment(IdStr(transformer.Transform<Identifier>(lp, 6)))));
	auto &metrics_opt = lp.Child<OptionalParseResult>(7);
	if (metrics_opt.HasResult()) {
		auto metrics = TransformIdentListFromParens(transformer, UnwrapNode(metrics_opt.GetResult()).Cast<ListParseResult>().GetChild(1));
		args.push_back(NamedArg("metrics", MakeStringListExpr(metrics)));
	}
	AppendArgs(args, TransformOptWithOptions(transformer, lp.Child<OptionalParseResult>(8)));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("bootstrap_ci", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityFitWeightsExpr(PEGTransformer &transformer,
                                                                  ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, lp.GetChild(6))));

	auto &clauses_opt = lp.Child<OptionalParseResult>(7);
	if (clauses_opt.HasResult()) {
		bool has_from = false;
		bool has_against = false;
		bool has_overrides = false;
		bool has_labels = false;
		bool has_catalogue = false;
		bool has_rules = false;
		bool has_hierarchy = false;
		bool has_with = false;
		for (auto &item : clauses_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &node = UnwrapNode(item.get());
			const string head = ExtractFirstToken(node);
			auto &cp = node.Cast<ListParseResult>();
			if (head == "FROM") {
				CheckNoDuplicateClause(has_from, "FROM", "SIMILARITY FIT COVERAGE WEIGHTS");
				auto spec = ParseTreeTableClause(transformer, cp, 1, 2, "SIMILARITY FIT COVERAGE WEIGHTS");
				if (spec.has_index) {
					throw ParserException("SIMILARITY FIT COVERAGE WEIGHTS: INDEX is not supported");
				}
				args.push_back(NamedStrArg("nodes_table", spec.nodes_table));
				if (spec.no_attrs) {
					args.push_back(NamedNullArg("attrs_table"));
				} else if (spec.has_attrs) {
					args.push_back(NamedStrArg("attrs_table", spec.attrs_table));
				}
			} else if (head == "AGAINST") {
				CheckNoDuplicateClause(has_against, "AGAINST", "SIMILARITY FIT COVERAGE WEIGHTS");
				auto spec = ParseTreeTableClause(transformer, cp, 1, 2, "SIMILARITY FIT COVERAGE WEIGHTS");
				if (spec.has_index) {
					throw ParserException("SIMILARITY FIT COVERAGE WEIGHTS: INDEX is not supported");
				}
				args.push_back(NamedStrArg("candidate_nodes_table", spec.nodes_table));
				if (spec.no_attrs) {
					args.push_back(NamedNullArg("candidate_attrs_table"));
				} else if (spec.has_attrs) {
					args.push_back(NamedStrArg("candidate_attrs_table", spec.attrs_table));
				}
			} else if (head == "OVERRIDES") {
				CheckNoDuplicateClause(has_overrides, "OVERRIDES", "SIMILARITY FIT COVERAGE WEIGHTS");
				args.push_back(NamedStrArg("overrides_table", MakeQualifiedNameSql(transformer, cp.GetChild(1))));
			} else if (head == "LABELS") {
				CheckNoDuplicateClause(has_labels, "LABELS", "SIMILARITY FIT COVERAGE WEIGHTS");
				args.push_back(NamedStrArg("label_table", MakeQualifiedNameSql(transformer, cp.GetChild(1))));
				auto &mode_opt = cp.Child<OptionalParseResult>(2);
				if (mode_opt.HasResult()) {
					args.push_back(NamedStrArg("labels", StringUtil::Lower(ExtractFirstToken(mode_opt.GetResult()))));
				}
			} else if (head == "CATALOGUE") {
				CheckNoDuplicateClause(has_catalogue, "CATALOGUE", "SIMILARITY FIT COVERAGE WEIGHTS");
				args.push_back(NamedStrArg("default_bounds", "catalogue"));
				args.push_back(NamedStrArg("templates_table", MakeQualifiedNameSql(transformer, cp.GetChild(1))));
			} else if (head == "RULES") {
				CheckNoDuplicateClause(has_rules, "RULES", "SIMILARITY FIT COVERAGE WEIGHTS");
				args.push_back(NamedStrArg("rules_table", MakeQualifiedNameSql(transformer, cp.GetChild(1))));
			} else if (head == "HIERARCHY") {
				CheckNoDuplicateClause(has_hierarchy, "HIERARCHY", "SIMILARITY FIT COVERAGE WEIGHTS");
				args.push_back(NamedStrArg("class_hierarchy", MakeQualifiedNameSql(transformer, cp.GetChild(1))));
				auto &cred_opt = cp.Child<OptionalParseResult>(2);
				if (cred_opt.HasResult()) {
					auto &inner =
					    PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(cred_opt.GetResult())).Cast<ListParseResult>();
					args.push_back(NamedArg("generalization_credit", transformer.Transform<unique_ptr<ParsedExpression>>(inner, 1)));
				}
			} else if (head == "WITH") {
				CheckNoDuplicateClause(has_with, "WITH", "SIMILARITY FIT COVERAGE WEIGHTS");
				auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(cp.GetChild(1)));
				for (auto &op : PEGTransformerFactory::ExtractParseResultsFromList(inner)) {
					args.push_back(transformer.Transform<FunctionArgument>(op.get()));
				}
			} else {
				throw ParserException("SIMILARITY FIT COVERAGE WEIGHTS: unexpected clause '%s'", head);
			}
		}
	}
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("fit_coverage_weights", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityIndexMinhashExpr(PEGTransformer &transformer,
                                                                    ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.push_back(NamedStrArg("feature_table", MakeQualifiedNameSql(transformer, lp.GetChild(5))));
	ApplyColMappingArgs(args, ParseEntityColMapping(transformer, lp.Child<OptionalParseResult>(6)));
	AppendArgs(args, TransformOptWithOptions(transformer, lp.Child<OptionalParseResult>(7)));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("minhash_index", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityIndexBandsExpr(PEGTransformer &transformer,
                                                                  ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, lp.GetChild(5))));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("minhash_bands", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityClusterAtomExpr(PEGTransformer &transformer,
                                                                   ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, lp.GetChild(3))));

	bool has_cols = false;
	bool has_threshold = false;
	bool has_with = false;
	string left_col;
	string right_col;
	string score_col;
	unique_ptr<ParsedExpression> threshold_expr;
	vector<FunctionArgument> with_opts;

	auto &opts_opt = lp.Child<OptionalParseResult>(4);
	if (opts_opt.HasResult()) {
		for (auto &item : opts_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &node = UnwrapNode(item.get());
			const string head = ExtractFirstToken(node);
			if (head == "THRESHOLD") {
				CheckNoDuplicateClause(has_threshold, "THRESHOLD", "SIMILARITY CLUSTER");
				threshold_expr = transformer.Transform<unique_ptr<ParsedExpression>>(node.Cast<ListParseResult>(), 1);
			} else if (head == "WITH") {
				CheckNoDuplicateClause(has_with, "WITH", "SIMILARITY CLUSTER");
				auto &inner =
				    PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(node.Cast<ListParseResult>().GetChild(1)));
				for (auto &op : PEGTransformerFactory::ExtractParseResultsFromList(inner)) {
					with_opts.push_back(transformer.Transform<FunctionArgument>(op.get()));
				}
			} else if (head == "(") {
				CheckNoDuplicateClause(has_cols, "columns", "SIMILARITY CLUSTER");
				auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(node)).Cast<ListParseResult>();
				left_col = FormatIdentifierSegment(IdStr(transformer.Transform<Identifier>(inner, 0)));
				right_col = FormatIdentifierSegment(IdStr(transformer.Transform<Identifier>(inner, 2)));
				auto &sc_opt = inner.Child<OptionalParseResult>(3);
				if (sc_opt.HasResult()) {
					auto &sp = UnwrapNode(sc_opt.GetResult()).Cast<ListParseResult>();
					score_col = FormatIdentifierSegment(IdStr(transformer.Transform<Identifier>(sp, 2)));
				}
			} else {
				throw ParserException("SIMILARITY CLUSTER: unexpected clause '%s'", head);
			}
		}
	}
	if (threshold_expr) {
		args.push_back(NamedArg("threshold", std::move(threshold_expr)));
	}
	if (!left_col.empty()) {
		args.push_back(NamedStrArg("left_col", left_col));
		args.push_back(NamedStrArg("right_col", right_col));
	}
	if (!score_col.empty()) {
		args.push_back(NamedStrArg("score_col", score_col));
	}
	AppendArgs(args, std::move(with_opts));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("cluster_matches", std::move(args), is_sql));
}

//===----------------------------------------------------------------------===//
// Tier 6 Transformers — AAS Pipelines & Capability Search (SelectAtom)
//===----------------------------------------------------------------------===//

void ParseAasFileOpts(PEGTransformer &transformer, OptionalParseResult &opts_opt, bool allow_id, string &id_sql,
                      string &units_sql, const char *ctx) {
	if (!opts_opt.HasResult()) {
		return;
	}
	bool has_id = false;
	bool has_units = false;
	for (auto &item : opts_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
		auto &node = UnwrapNode(item.get()).Cast<ListParseResult>();
		const string head = ExtractFirstToken(node.GetChild(0));
		if (head == "ID") {
			if (!allow_id) {
				throw ParserException("%s: ID clause is not supported", ctx);
			}
			CheckNoDuplicateClause(has_id, "ID", ctx);
			id_sql = transformer.Transform<unique_ptr<ParsedExpression>>(node, 1)->ToString();
		} else if (head == "UNITS") {
			CheckNoDuplicateClause(has_units, "UNITS", ctx);
			units_sql = WrapUnitsSubquerySql(transformer.Transform<QualifiedName>(node, 1));
		}
	}
}

unique_ptr<SelectStatement> BuildSimilarityAasTreesStmt(PEGTransformer &transformer, ParseResult &parse_result,
                                                       bool is_glob) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	const idx_t opt_idx = is_glob ? 6 : 7;
	string from_sql;
	string col_sql;
	ResolveAasFromTarget(transformer, lp, 5, is_glob, from_sql, col_sql, "AAS TREES FROM");

	string id_sql;
	string units_sql;
	ParseAasFileOpts(transformer, lp.Child<OptionalParseResult>(opt_idx), true, id_sql, units_sql, "AAS TREES");

	string as_mode = "NODES";
	auto &as_opt = lp.Child<OptionalParseResult>(opt_idx + 1);
	if (as_opt.HasResult()) {
		as_mode = ExtractFirstToken(UnwrapNode(as_opt.GetResult()).Cast<ListParseResult>().GetChild(1));
	}

	string call_sql = "aas_to_trees(" + col_sql;
	if (!units_sql.empty()) {
		call_sql += ", " + (id_sql.empty() ? "NULL" : id_sql) + ", " + units_sql;
	} else if (!id_sql.empty()) {
		call_sql += ", " + id_sql;
	}
	call_sql += ")";
	return BuildTreeProjectionSql(call_sql, from_sql, as_mode, is_sql);
}

arena_ptr<TransformResultValue> TransformSimilarityAasTreesGlobExpr(PEGTransformer &transformer,
                                                                    ParseResult &parse_result) {
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    BuildSimilarityAasTreesStmt(transformer, parse_result, true));
}
arena_ptr<TransformResultValue> TransformSimilarityAasTreesTableExpr(PEGTransformer &transformer,
                                                                     ParseResult &parse_result) {
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    BuildSimilarityAasTreesStmt(transformer, parse_result, false));
}

unique_ptr<SelectStatement> BuildSimilarityAasIssuesOrQualityStmt(PEGTransformer &transformer,
                                                                  ParseResult &parse_result, bool is_glob) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	const string verb = ExtractFirstToken(lp.GetChild(3));
	const bool is_issues = (verb == "ISSUES");
	const idx_t opt_idx = is_glob ? 6 : 7;
	string from_sql;
	string col_sql;
	ResolveAasFromTarget(transformer, lp, 5, is_glob, from_sql, col_sql,
	                     is_issues ? "AAS ISSUES FROM" : "AAS QUALITY FROM");

	string id_sql;
	string units_sql;
	ParseAasFileOpts(transformer, lp.Child<OptionalParseResult>(opt_idx), is_issues, id_sql, units_sql,
	                 is_issues ? "AAS ISSUES" : "AAS QUALITY");

	string call_sql = (is_issues ? "aas_issues(" : "aas_quality(") + col_sql;
	if (is_issues) {
		if (!units_sql.empty()) {
			call_sql += ", " + (id_sql.empty() ? "NULL" : id_sql) + ", " + units_sql;
		} else if (!id_sql.empty()) {
			call_sql += ", " + id_sql;
		}
	} else if (!units_sql.empty()) {
		call_sql += ", " + units_sql;
	}
	call_sql += ")";

	const char *alias = is_issues ? "i" : "q";
	string sql;
	if (is_glob) {
		sql = string("SELECT filename, ") + alias + ".* FROM (SELECT filename, unnest(" + call_sql + ") AS " + alias +
		      " FROM " + from_sql + ")";
	} else {
		sql = string("SELECT ") + alias + ".* FROM (SELECT unnest(" + call_sql + ") AS " + alias + " FROM " + from_sql +
		      ")";
	}
	return MaybeWrapSql(ParseStandardSelect(sql), is_sql);
}

arena_ptr<TransformResultValue> TransformSimilarityAasIssuesOrQualityGlobExpr(PEGTransformer &transformer,
                                                                              ParseResult &parse_result) {
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    BuildSimilarityAasIssuesOrQualityStmt(transformer, parse_result, true));
}
arena_ptr<TransformResultValue> TransformSimilarityAasIssuesOrQualityTableExpr(PEGTransformer &transformer,
                                                                               ParseResult &parse_result) {
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    BuildSimilarityAasIssuesOrQualityStmt(transformer, parse_result, false));
}

unique_ptr<SelectStatement> BuildSimilarityAasHierarchyStmt(PEGTransformer &transformer, ParseResult &parse_result,
                                                            bool is_glob) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	string from_sql;
	string col_sql;
	ResolveAasFromTarget(transformer, lp, 5, is_glob, from_sql, col_sql, "AAS HIERARCHY FROM");
	const string sql = "SELECT unnest(aas_class_hierarchy(" + col_sql + "), recursive := true) FROM " + from_sql;
	return MaybeWrapSql(ParseStandardSelect(sql), is_sql);
}

arena_ptr<TransformResultValue> TransformSimilarityAasHierarchyGlobExpr(PEGTransformer &transformer,
                                                                        ParseResult &parse_result) {
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    BuildSimilarityAasHierarchyStmt(transformer, parse_result, true));
}
arena_ptr<TransformResultValue> TransformSimilarityAasHierarchyTableExpr(PEGTransformer &transformer,
                                                                         ParseResult &parse_result) {
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    BuildSimilarityAasHierarchyStmt(transformer, parse_result, false));
}

arena_ptr<TransformResultValue> TransformSimilarityAasFindExpr(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	auto key_expr = transformer.Transform<unique_ptr<ParsedExpression>>(lp, 4);
	auto req_raw = transformer.Transform<unique_ptr<ParsedExpression>>(lp, 6);

	bool has_lang = false;
	bool has_units = false;
	bool has_in = false;
	bool has_with = false;
	unique_ptr<ParsedExpression> lang_expr;
	string units_table_str;
	string attrs_table;
	vector<FunctionArgument> with_opts;
	auto &opts_opt = lp.Child<OptionalParseResult>(7);
	if (opts_opt.HasResult()) {
		for (auto &item : opts_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &node = UnwrapNode(item.get()).Cast<ListParseResult>();
			const string head = ExtractFirstToken(node.GetChild(0));
			if (head == "LANG") {
				CheckNoDuplicateClause(has_lang, "LANG", "AAS FIND");
				lang_expr = transformer.Transform<unique_ptr<ParsedExpression>>(node, 1);
			} else if (head == "UNITS") {
				CheckNoDuplicateClause(has_units, "UNITS", "AAS FIND");
				units_table_str = MakeQualifiedNameSql(transformer, node.GetChild(1));
			} else if (head == "IN") {
				CheckNoDuplicateClause(has_in, "IN", "AAS FIND");
				attrs_table = MakeQualifiedNameSql(transformer, node.GetChild(1));
			} else if (head == "WITH") {
				CheckNoDuplicateClause(has_with, "WITH", "AAS FIND");
				auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(node.GetChild(1)));
				for (auto &op : PEGTransformerFactory::ExtractParseResultsFromList(inner)) {
					with_opts.push_back(transformer.Transform<FunctionArgument>(op.get()));
				}
			}
		}
	}
	if ((has_lang || has_units) && !IsStringLiteral(*req_raw)) {
		throw ParserException("AAS FIND: LANG / UNITS require a string literal after SATISFYING");
	}

	vector<FunctionArgument> args;
	args.emplace_back(std::move(key_expr));
	if (has_units) {
		args.emplace_back(std::move(req_raw));
		if (has_lang) {
			args.push_back(NamedArg("lang", std::move(lang_expr)));
		}
		args.push_back(NamedStrArg("unit_table", units_table_str));
	} else {
		// Smart lowering #4: string literal auto-wraps in parse_quantity(..., lang)
		auto req_expr = WrapQuantityIfLiteral(std::move(req_raw), std::move(lang_expr), nullptr);
		args.emplace_back(std::move(req_expr));
	}
	if (has_in) {
		args.push_back(NamedStrArg("attrs_table", attrs_table));
	}
	AppendArgs(args, std::move(with_opts));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("attrs_satisfying", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityAasExportCatalogueOnlyExpr(PEGTransformer &transformer,
                                                                              ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.push_back(NamedStrArg(
	    "catalogue_table",
	    MakeQualifiedNameSql(transformer, UnwrapNode(lp.GetChild(4)).Cast<ListParseResult>().GetChild(1))));
	auto &for_opt = lp.Child<OptionalParseResult>(5);
	if (for_opt.HasResult()) {
		auto ids = TransformExprListFromParens(transformer, UnwrapNode(for_opt.GetResult()).Cast<ListParseResult>().GetChild(1));
		args.push_back(NamedArg("tree_ids", MakeListFromExpressions(std::move(ids))));
	}
	AppendArgs(args, TransformOptWithOptions(transformer, lp.Child<OptionalParseResult>(6)));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("aas_export", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityAasExportExpr(PEGTransformer &transformer,
                                                                 ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	auto &nodes_opt = lp.Child<OptionalParseResult>(4);
	if (nodes_opt.HasResult()) {
		auto &np = UnwrapNode(nodes_opt.GetResult()).Cast<ListParseResult>();
		args.push_back(NamedStrArg("nodes_table", MakeQualifiedNameSql(transformer, np.GetChild(0))));
		auto &attrs_opt = np.Child<OptionalParseResult>(1);
		if (attrs_opt.HasResult()) {
			auto &inner =
			    PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(attrs_opt.GetResult())).Cast<ListParseResult>();
			args.push_back(NamedStrArg("attrs_table", MakeQualifiedNameSql(transformer, inner.GetChild(1))));
		}
	}
	auto &cat_opt = lp.Child<OptionalParseResult>(5);
	if (cat_opt.HasResult()) {
		args.push_back(NamedStrArg(
		    "catalogue_table",
		    MakeQualifiedNameSql(transformer, UnwrapNode(cat_opt.GetResult()).Cast<ListParseResult>().GetChild(1))));
	}
	auto &for_opt = lp.Child<OptionalParseResult>(6);
	if (for_opt.HasResult()) {
		auto ids = TransformExprListFromParens(transformer, UnwrapNode(for_opt.GetResult()).Cast<ListParseResult>().GetChild(1));
		args.push_back(NamedArg("tree_ids", MakeListFromExpressions(std::move(ids))));
	}
	AppendArgs(args, TransformOptWithOptions(transformer, lp.Child<OptionalParseResult>(7)));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("aas_export", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityAasCoverageResultExpr(PEGTransformer &transformer,
                                                                         ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, lp.GetChild(6))));
	auto &pref_opt = lp.Child<OptionalParseResult>(7);
	if (pref_opt.HasResult()) {
		args.push_back(NamedArg(
		    "id_prefix",
		    transformer.Transform<unique_ptr<ParsedExpression>>(UnwrapNode(pref_opt.GetResult()).Cast<ListParseResult>(), 1)));
	}
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("aas_coverage_result", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityAasSuggestSemanticIdExpr(PEGTransformer &transformer,
                                                                            ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, lp.GetChild(7))));
	args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, lp.GetChild(9))));
	auto &using_opt = lp.Child<OptionalParseResult>(10);
	if (using_opt.HasResult()) {
		auto &up = UnwrapNode(using_opt.GetResult()).Cast<ListParseResult>();
		args.push_back(NamedStrArg("mode", (ExtractFirstToken(up.GetChild(1)) == "LATE") ? "late_interaction" : "centroid"));
	}
	AppendArgs(args, TransformOptWithOptions(transformer, lp.Child<OptionalParseResult>(11)));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("suggest_semantic_id", std::move(args), is_sql));
}

//===----------------------------------------------------------------------===//
// Tier 7 Transformers — ERP, Embeddings & Introspection
//===----------------------------------------------------------------------===//

arena_ptr<TransformResultValue> TransformSimilarityErpSapBomExpr(PEGTransformer &transformer,
                                                                 ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(lp.GetChild(6))).Cast<ListParseResult>();
	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, inner.GetChild(0))));
	args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, inner.GetChild(2))));
	args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, inner.GetChild(4))));
	auto &stas_opt = inner.Child<OptionalParseResult>(5);
	if (stas_opt.HasResult()) {
		auto &sp = UnwrapNode(stas_opt.GetResult()).Cast<ListParseResult>();
		args.push_back(NamedStrArg("stas_table", MakeQualifiedNameSql(transformer, sp.GetChild(2))));
	}

	bool has_asof = false;
	bool has_usage = false;
	bool has_alt = false;
	bool has_with = false;
	vector<FunctionArgument> with_opts;
	auto &opts_opt = lp.Child<OptionalParseResult>(7);
	if (opts_opt.HasResult()) {
		for (auto &item : opts_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &node = UnwrapNode(item.get()).Cast<ListParseResult>();
			const string head = ExtractFirstToken(node.GetChild(0));
			if (head == "AS") {
				CheckNoDuplicateClause(has_asof, "AS OF", "SIMILARITY ERP SAP BOM");
				args.push_back(NamedArg("reference_date", transformer.Transform<unique_ptr<ParsedExpression>>(node, 2)));
			} else if (head == "USAGE") {
				CheckNoDuplicateClause(has_usage, "USAGE", "SIMILARITY ERP SAP BOM");
				args.push_back(NamedArg("bom_usage", transformer.Transform<unique_ptr<ParsedExpression>>(node, 1)));
			} else if (head == "ALTERNATIVE") {
				CheckNoDuplicateClause(has_alt, "ALTERNATIVE", "SIMILARITY ERP SAP BOM");
				args.push_back(NamedArg("bom_alternative", transformer.Transform<unique_ptr<ParsedExpression>>(node, 1)));
			} else if (head == "WITH") {
				CheckNoDuplicateClause(has_with, "WITH", "SIMILARITY ERP SAP BOM");
				auto &w_inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(node.GetChild(1)));
				for (auto &op : PEGTransformerFactory::ExtractParseResultsFromList(w_inner)) {
					with_opts.push_back(transformer.Transform<FunctionArgument>(op.get()));
				}
			}
		}
	}
	AppendArgs(args, std::move(with_opts));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("sap_to_bom_items", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityErpSapMaterialsExpr(PEGTransformer &transformer,
                                                                       ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, lp.GetChild(6))));
	auto &desc_opt = lp.Child<OptionalParseResult>(7);
	auto with_args = TransformOptWithOptions(transformer, lp.Child<OptionalParseResult>(8));
	if (!desc_opt.HasResult()) {
		AppendArgs(args, std::move(with_args));
		return transformer.MakeResult<unique_ptr<SelectStatement>>(
		    MakeTableFunctionSelect("sap_to_materials", std::move(args), is_sql));
	}
	auto &dp = UnwrapNode(desc_opt.GetResult()).Cast<ListParseResult>();
	args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, dp.GetChild(1))));
	auto &lang_opt = dp.Child<OptionalParseResult>(2);
	if (lang_opt.HasResult()) {
		args.push_back(NamedArg(
		    "language",
		    transformer.Transform<unique_ptr<ParsedExpression>>(UnwrapNode(lang_opt.GetResult()).Cast<ListParseResult>(), 1)));
	}
	AppendArgs(args, std::move(with_args));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("sap_to_materials_with_desc", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityErpSapDescriptionsExpr(PEGTransformer &transformer,
                                                                          ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.push_back(NamedStrArg("makt_table", MakeQualifiedNameSql(transformer, lp.GetChild(6))));
	auto &lang_opt = lp.Child<OptionalParseResult>(7);
	if (lang_opt.HasResult()) {
		args.push_back(NamedArg(
		    "language",
		    transformer.Transform<unique_ptr<ParsedExpression>>(UnwrapNode(lang_opt.GetResult()).Cast<ListParseResult>(), 1)));
	}
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("extract_material_descriptions", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityErpD365MaterialsExpr(PEGTransformer &transformer,
                                                                        ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(MakeQualifiedNameSql(transformer, lp.GetChild(6))));
	AppendArgs(args, TransformOptWithOptions(transformer, lp.Child<OptionalParseResult>(7)));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("dynamics365_to_materials", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityErpD365BomHeaderExpr(PEGTransformer &transformer,
                                                                        ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.push_back(NamedStrArg("bom_version", MakeQualifiedNameSql(transformer, lp.GetChild(7))));

	bool has_tbl = false;
	bool has_asof = false;
	bool has_with = false;
	vector<FunctionArgument> with_opts;
	auto &opts_opt = lp.Child<OptionalParseResult>(8);
	if (opts_opt.HasResult()) {
		for (auto &item : opts_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &node = UnwrapNode(item.get()).Cast<ListParseResult>();
			const string head = ExtractFirstToken(node.GetChild(0));
			if (head == "TABLE" || head == "BOMTABLE") {
				CheckNoDuplicateClause(has_tbl, "TABLE / BOMTABLE", "SIMILARITY ERP D365 BOM HEADER");
				args.push_back(NamedStrArg("bom_table", MakeQualifiedNameSql(transformer, node.GetChild(1))));
			} else if (head == "AS") {
				CheckNoDuplicateClause(has_asof, "AS OF", "SIMILARITY ERP D365 BOM HEADER");
				args.push_back(NamedArg("reference_date", transformer.Transform<unique_ptr<ParsedExpression>>(node, 2)));
			} else if (head == "WITH") {
				CheckNoDuplicateClause(has_with, "WITH", "SIMILARITY ERP D365 BOM HEADER");
				auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(node.GetChild(1)));
				for (auto &op : PEGTransformerFactory::ExtractParseResultsFromList(inner)) {
					with_opts.push_back(transformer.Transform<FunctionArgument>(op.get()));
				}
			}
		}
	}
	AppendArgs(args, std::move(with_opts));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("dynamics365_to_bom_header", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityErpD365BomComponentsExpr(PEGTransformer &transformer,
                                                                            ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.push_back(NamedStrArg("bom_lines", MakeQualifiedNameSql(transformer, lp.GetChild(7))));
	args.push_back(NamedStrArg("bom_version", MakeQualifiedNameSql(transformer, lp.GetChild(9))));

	bool has_asof = false;
	bool has_with = false;
	vector<FunctionArgument> with_opts;
	auto &opts_opt = lp.Child<OptionalParseResult>(10);
	if (opts_opt.HasResult()) {
		for (auto &item : opts_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &node = UnwrapNode(item.get()).Cast<ListParseResult>();
			const string head = ExtractFirstToken(node.GetChild(0));
			if (head == "AS") {
				CheckNoDuplicateClause(has_asof, "AS OF", "SIMILARITY ERP D365 BOM COMPONENTS");
				args.push_back(NamedArg("reference_date", transformer.Transform<unique_ptr<ParsedExpression>>(node, 2)));
			} else if (head == "WITH") {
				CheckNoDuplicateClause(has_with, "WITH", "SIMILARITY ERP D365 BOM COMPONENTS");
				auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(node.GetChild(1)));
				for (auto &op : PEGTransformerFactory::ExtractParseResultsFromList(inner)) {
					with_opts.push_back(transformer.Transform<FunctionArgument>(op.get()));
				}
			}
		}
	}
	AppendArgs(args, std::move(with_opts));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("dynamics365_to_bom_component", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityEmbedJaccardExpr(PEGTransformer &transformer,
                                                                    ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	const string bom_table = MakeQualifiedNameSql(transformer, lp.GetChild(5));
	bool as_vectors = false;
	auto &as_opt = lp.Child<OptionalParseResult>(6);
	if (as_opt.HasResult()) {
		as_vectors = (ExtractFirstToken(UnwrapNode(as_opt.GetResult()).Cast<ListParseResult>().GetChild(1)) == "VECTORS");
	}
	if (!as_vectors) {
		vector<FunctionArgument> args;
		args.push_back(NamedStrArg("bom_table", bom_table));
		return transformer.MakeResult<unique_ptr<SelectStatement>>(
		    MakeTableFunctionSelect("compute_jaccard_embeddings", std::move(args), is_sql));
	}
	// Smart lowering #5: AS VECTORS auto-aggregates into FLOAT[128]
	const string sql =
	    "SELECT material_id, array_agg(minhash_value ORDER BY seed)::FLOAT[128] AS jaccard_embedding, "
	    "max(num_components) AS num_components FROM compute_jaccard_embeddings(bom_table := " +
	    QuoteLiteral(bom_table) + ") GROUP BY material_id";
	return transformer.MakeResult<unique_ptr<SelectStatement>>(MaybeWrapSql(ParseStandardSelect(sql), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityEmbedTransactionalExpr(PEGTransformer &transformer,
                                                                          ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.push_back(NamedStrArg("movements_table", MakeQualifiedNameSql(transformer, lp.GetChild(5))));
	AppendArgs(args, TransformOptWithOptions(transformer, lp.Child<OptionalParseResult>(6)));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("compute_transactional_embeddings", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityEmbedTextualExpr(PEGTransformer &transformer,
                                                                    ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.push_back(NamedStrArg("makt_table", MakeQualifiedNameSql(transformer, lp.GetChild(5))));

	bool has_lang = false;
	bool has_prov = false;
	bool has_with = false;
	vector<FunctionArgument> with_opts;
	auto &opts_opt = lp.Child<OptionalParseResult>(6);
	if (opts_opt.HasResult()) {
		for (auto &item : opts_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &node = UnwrapNode(item.get()).Cast<ListParseResult>();
			const string head = ExtractFirstToken(node.GetChild(0));
			if (head == "LANG") {
				CheckNoDuplicateClause(has_lang, "LANG", "SIMILARITY EMBED TEXTUAL");
				args.push_back(NamedArg("language", transformer.Transform<unique_ptr<ParsedExpression>>(node, 1)));
			} else if (head == "USING") {
				CheckNoDuplicateClause(has_prov, "USING", "SIMILARITY EMBED TEXTUAL");
				args.push_back(NamedArg("provider", transformer.Transform<unique_ptr<ParsedExpression>>(node, 1)));
			} else if (head == "WITH") {
				CheckNoDuplicateClause(has_with, "WITH", "SIMILARITY EMBED TEXTUAL");
				auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(node.GetChild(1)));
				for (auto &op : PEGTransformerFactory::ExtractParseResultsFromList(inner)) {
					with_opts.push_back(transformer.Transform<FunctionArgument>(op.get()));
				}
			}
		}
	}
	AppendArgs(args, std::move(with_opts));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("compute_textual_embeddings", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityEmbedFusedExpr(PEGTransformer &transformer,
                                                                  ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	auto &w_opt = lp.Child<OptionalParseResult>(4);
	if (w_opt.HasResult()) {
		bool has_s = false;
		bool has_t = false;
		bool has_x = false;
		unique_ptr<ParsedExpression> ws;
		unique_ptr<ParsedExpression> wt;
		unique_ptr<ParsedExpression> wx;
		auto &wp = UnwrapNode(w_opt.GetResult()).Cast<ListParseResult>();
		auto &inner = PEGTransformerFactory::ExtractResultFromParens(UnwrapToParens(wp.GetChild(1)));
		for (auto &item : PEGTransformerFactory::ExtractParseResultsFromList(inner)) {
			auto &ip = UnwrapNode(item.get()).Cast<ListParseResult>();
			const string head = ExtractFirstToken(ip.GetChild(0));
			auto val = transformer.Transform<unique_ptr<ParsedExpression>>(ip, 1);
			if (head == "STRUCTURAL") {
				CheckNoDuplicateClause(has_s, "STRUCTURAL", "SIMILARITY EMBED FUSED WEIGHTS");
				ws = std::move(val);
			} else if (head == "TEXTUAL") {
				CheckNoDuplicateClause(has_t, "TEXTUAL", "SIMILARITY EMBED FUSED WEIGHTS");
				wt = std::move(val);
			} else if (head == "TRANSACTIONAL") {
				CheckNoDuplicateClause(has_x, "TRANSACTIONAL", "SIMILARITY EMBED FUSED WEIGHTS");
				wx = std::move(val);
			}
		}
		// When WEIGHTS is explicit, omitted modalities default to 0.0 (avoiding silent 0.5 textual default).
		args.push_back(NamedArg("weights_structural", ws ? std::move(ws) : ConstantExpression::Number("0.0")));
		args.push_back(NamedArg("weights_textual", wt ? std::move(wt) : ConstantExpression::Number("0.0")));
		args.push_back(NamedArg("weights_transactional", wx ? std::move(wx) : ConstantExpression::Number("0.0")));
	}
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("compute_fused_embeddings", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityEmbedTsFeaturesExpr(PEGTransformer &transformer,
                                                                       ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	vector<FunctionArgument> args;
	args.push_back(NamedStrArg("movements_table", MakeQualifiedNameSql(transformer, lp.GetChild(6))));
	AppendArgs(args, TransformOptWithOptions(transformer, lp.Child<OptionalParseResult>(7)));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelect("extract_ts_features", std::move(args), is_sql));
}

arena_ptr<TransformResultValue> TransformSimilarityEmbedStatisticsExpr(PEGTransformer &transformer,
                                                                       ParseResult &parse_result) {
	auto &lp = parse_result.Cast<ListParseResult>();
	const bool is_sql = lp.Child<OptionalParseResult>(2).HasResult();
	const bool domain_only = lp.Child<OptionalParseResult>(6).HasResult();
	vector<FunctionArgument> args;
	args.push_back(NamedStrArg("movements_table", MakeQualifiedNameSql(transformer, lp.GetChild(5))));
	AppendArgs(args, TransformOptWithOptions(transformer, lp.Child<OptionalParseResult>(7)));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(MakeTableFunctionSelect(
	    domain_only ? "compute_domain_specific_statistics" : "recompute_embedding_statistics", std::move(args), is_sql));
}

// SHOW SIMILARITY UNITS / STATISTICS / STATUS (DescribeStatement -> QueryNode)
arena_ptr<TransformResultValue> TransformSimilarityShowUnitsExpr(PEGTransformer &transformer, ParseResult &) {
	auto stmt = MakeTableFunctionSelect("quantity_units", {}, false);
	unique_ptr<QueryNode> node = std::move(stmt->node);
	return transformer.MakeResult<unique_ptr<QueryNode>>(std::move(node));
}

arena_ptr<TransformResultValue> TransformSimilarityShowStatisticsExpr(PEGTransformer &transformer, ParseResult &) {
	auto stmt = MakeTableFunctionSelect("check_statistics_freshness", {}, false);
	unique_ptr<QueryNode> node = std::move(stmt->node);
	return transformer.MakeResult<unique_ptr<QueryNode>>(std::move(node));
}

arena_ptr<TransformResultValue> TransformSimilarityShowStatusExpr(PEGTransformer &transformer, ParseResult &) {
	auto stmt = ParseStandardSelect(
	    "SELECT check_anofox_forecast_available() AS anofox_forecast_available, "
	    "check_duckpgq_available() AS duckpgq_available, "
	    "(SELECT count(*) > 0 FROM duckdb_extensions() WHERE extension_name = 'vss' AND loaded) AS vss_loaded, "
	    "f.stat_count, f.max_samples, f.current_version, f.last_updated, f.is_fresh, "
	    "(SELECT count(*) FROM quantity_units()) AS builtin_unit_count "
	    "FROM check_statistics_freshness() f");
	unique_ptr<QueryNode> node = std::move(stmt->node);
	return transformer.MakeResult<unique_ptr<QueryNode>>(std::move(node));
}

//===----------------------------------------------------------------------===//
// Registration & Dual-Extension Classes (macOS-safe catch)
//===----------------------------------------------------------------------===//

class SimilarityGrammarExtension final : public GrammarExtension {
public:
	SimilarityGrammarExtension()
	    : GrammarExtension("similarity",
	                       "Composable SQL syntax for similarity search, coverage, BOM graphs, AAS, and ERP workflows") {
	}

	vector<GrammarChange> GetChanges() const override {
		return BuildSimilarityGrammarChanges();
	}
};

class SimilarityDialectExtension final : public DialectExtension {
public:
	SimilarityDialectExtension() : DialectExtension("similarity") {
	}

	void ApplyGrammarChanges(GrammarChangesInput &input) override {
		for (const auto &change : BuildSimilarityGrammarChanges()) {
			change.Apply(input.parsed_grammar);
		}
	}
};

// Catch std::exception (never InvalidInputException &) because macOS matches
// catch clauses by type_info address across separate extension images.
bool IsAlreadyRegisteredException(const std::exception &ex) {
	return ErrorData(ex).Type() == ExceptionType::INVALID_INPUT &&
	       StringUtil::Contains(StringUtil::Lower(ex.what()), "already");
}

} // namespace

//===----------------------------------------------------------------------===//
// Single Source of Truth: 7-Tier Grammar (Strictly Similarity*-prefixed)
//===----------------------------------------------------------------------===//

vector<GrammarChange> BuildSimilarityGrammarChanges() {
	vector<GrammarChange> c;

	// Shared contextual helpers (ZERO ReservedKeyword additions)
	c.push_back(GrammarChange::AddRule("SimilaritySqlFlag <- 'SQL'"));
	c.push_back(GrammarChange::AddRule("SimilarityTableColSeg <- '.' ColLabel"));
	c.push_back(GrammarChange::AddRule("SimilarityTableColRef <- ColId SimilarityTableColSeg*"));
	c.push_back(GrammarChange::AddRule("SimilarityWithOption <- ColLabelOrString ('=' / ':=') Expression",
	                                   MakeFinalizeProcess<TransformSimilarityWithOptionExpr>));
	c.push_back(GrammarChange::AddRule("SimilarityWithOptions <- 'WITH' Parens(List(SimilarityWithOption))"));
	c.push_back(GrammarChange::AddRule("SimilarityTopClause <- 'TOP' PrefixExpression"));
	c.push_back(GrammarChange::AddRule("SimilarityDepthClause <- 'DEPTH' PrefixExpression"));
	c.push_back(GrammarChange::AddRule("SimilarityInTableClause <- 'IN' QualifiedName"));
	c.push_back(GrammarChange::AddRule("SimilarityMovementsClause <- 'MOVEMENTS' QualifiedName"));
	c.push_back(GrammarChange::AddRule("SimilarityIdClause <- 'ID' BaseExpression"));
	c.push_back(GrammarChange::AddRule("SimilarityLangClause <- 'LANG' BaseExpression"));
	c.push_back(GrammarChange::AddRule("SimilarityUnitsClause <- 'UNITS' QualifiedName"));
	c.push_back(GrammarChange::AddRule("SimilaritySourceClause <- 'SOURCE' BaseExpression"));
	c.push_back(GrammarChange::AddRule("SimilarityPrefixClause <- 'PREFIX' BaseExpression"));
	c.push_back(GrammarChange::AddRule("SimilarityCatalogueExprClause <- 'CATALOGUE' BaseExpression"));
	c.push_back(GrammarChange::AddRule("SimilarityCatalogueTableClause <- 'CATALOGUE' QualifiedName"));
	c.push_back(GrammarChange::AddRule("SimilarityForListClause <- 'FOR' Parens(List(Expression))"));
	c.push_back(GrammarChange::AddRule("SimilarityFromTable <- 'FROM' QualifiedName"));
	c.push_back(GrammarChange::AddRule("SimilarityAsOfClause <- 'AS' 'OF' BaseExpression"));
	c.push_back(GrammarChange::AddRule("SimilarityUsingMode <- 'USING' (('LATE' 'INTERACTION') / 'CENTROID')"));

	c.push_back(GrammarChange::AddRule("SimilarityWeightColSpec <- 'WEIGHT' ColLabelOrString"));
	c.push_back(GrammarChange::AddRule("SimilarityUnweightedSpec <- 'UNWEIGHTED'"));
	c.push_back(
	    GrammarChange::AddRule("SimilarityColMapTail <- ',' (SimilarityWeightColSpec / SimilarityUnweightedSpec)"));
	c.push_back(
	    GrammarChange::AddRule("SimilarityEntityColMap <- Parens(ColLabelOrString ',' ColLabelOrString SimilarityColMapTail?)"));

	c.push_back(GrammarChange::AddRule("SimilarityTverskyParam <- ('ALPHA' / 'BETA') PrefixExpression"));
	c.push_back(GrammarChange::AddRule("SimilarityTverskyParams <- Parens(List(SimilarityTverskyParam))"));

	c.push_back(GrammarChange::AddRule("SimilarityTreeAttrsOpt <- 'ATTRS' QualifiedName"));
	c.push_back(GrammarChange::AddRule("SimilarityTreeNoAttrsOpt <- 'NO' 'ATTRS'"));
	c.push_back(GrammarChange::AddRule("SimilarityTreeIndexOpt <- 'INDEX' QualifiedName"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityTreeTableOpt <- SimilarityTreeAttrsOpt / SimilarityTreeNoAttrsOpt / SimilarityTreeIndexOpt"));
	c.push_back(GrammarChange::AddRule("SimilarityTreeTableOpts <- Parens(List(SimilarityTreeTableOpt))"));

	c.push_back(GrammarChange::AddRule("SimilarityAsNodesKw <- 'NODES'"));
	c.push_back(GrammarChange::AddRule("SimilarityAsAttributesKw <- 'ATTRIBUTES'"));
	c.push_back(GrammarChange::AddRule("SimilarityAsRawKw <- 'RAW'"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityTreeAsClause <- 'AS' (SimilarityAsNodesKw / SimilarityAsAttributesKw / SimilarityAsRawKw)"));

	c.push_back(GrammarChange::AddRule("SimilarityAasFileOpt <- SimilarityIdClause / SimilarityUnitsClause"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityJsonTreeOpt <- SimilarityIdClause / SimilarityLangClause / SimilarityUnitsClause"));
	c.push_back(GrammarChange::AddRule("SimilarityQuantityOpt <- SimilarityLangClause / SimilarityUnitsClause"));

	//----------------------------------------------------------------------//
	// Tier 1: Inline Expressions (SingleExpression, strictly SIMILARITY-prefixed)
	//----------------------------------------------------------------------//
	c.push_back(GrammarChange::AddRule("SimilarityWlKernelOptItem <- SimilarityDepthClause / SimilarityInTableClause"));
	c.push_back(GrammarChange::AddRule("SimilarityWlKernelOpts <- Parens(List(SimilarityWlKernelOptItem))"));
	c.push_back(GrammarChange::AddRule("SimilarityScoreMetricWeightedJaccard <- 'WEIGHTED' 'JACCARD'"));
	c.push_back(GrammarChange::AddRule("SimilarityScoreMetricWeightedContainment <- 'WEIGHTED' 'CONTAINMENT'"));
	c.push_back(GrammarChange::AddRule("SimilarityScoreMetricWeightedTversky <- 'WEIGHTED' 'TVERSKY' SimilarityTverskyParams?"));
	c.push_back(GrammarChange::AddRule("SimilarityScoreMetricJaccard <- 'JACCARD'"));
	c.push_back(GrammarChange::AddRule("SimilarityScoreMetricContainment <- 'CONTAINMENT'"));
	c.push_back(GrammarChange::AddRule("SimilarityScoreMetricTversky <- 'TVERSKY' SimilarityTverskyParams?"));
	c.push_back(GrammarChange::AddRule("SimilarityScoreMetricWlKernel <- 'WL' 'KERNEL' SimilarityWlKernelOpts?"));
	c.push_back(GrammarChange::AddRule("SimilarityScoreMetricMaxsim <- 'MAXSIM'"));
	c.push_back(GrammarChange::AddRule("SimilarityScoreMetricBhattacharyya <- 'BHATTACHARYYA'"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityScoreMetricCalibratedCosine <- 'CALIBRATED' 'COSINE' Parens('FLOOR' PrefixExpression)"));
	c.push_back(GrammarChange::AddRule("SimilarityScoreMetricMinhash <- 'MINHASH'"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityScoreMetricCoverageKernel <- 'COVERAGE' 'KERNEL' SimilarityWithOptions?"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityScoreMetric <- SimilarityScoreMetricWeightedJaccard / SimilarityScoreMetricWeightedContainment / "
	    "SimilarityScoreMetricWeightedTversky / SimilarityScoreMetricJaccard / SimilarityScoreMetricContainment / "
	    "SimilarityScoreMetricTversky / SimilarityScoreMetricWlKernel / SimilarityScoreMetricMaxsim / "
	    "SimilarityScoreMetricBhattacharyya / SimilarityScoreMetricCalibratedCosine / SimilarityScoreMetricMinhash / "
	    "SimilarityScoreMetricCoverageKernel"));

	c.push_back(GrammarChange::AddRule(
	    "SimilarityScoreExpr <- 'SIMILARITY' 'SCORE' PrefixExpression 'AGAINST' PrefixExpression 'USING' SimilarityScoreMetric",
	    MakeFinalizeProcess<TransformSimilarityScoreExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityQuantityExpr <- 'SIMILARITY' 'QUANTITY' PrefixExpression SimilarityQuantityOpt*",
	    MakeFinalizeProcess<TransformSimilarityQuantityExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityNormalizeExpr <- 'SIMILARITY' 'NORMALIZE' PrefixExpression 'UNIT' PrefixExpression SimilarityUnitsClause?",
	    MakeFinalizeProcess<TransformSimilarityNormalizeExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilaritySatisfiesExpr <- 'SIMILARITY' 'SATISFIES' PrefixExpression 'FOR' PrefixExpression "
	    "SimilarityQuantityOpt* SimilarityWithOptions?",
	    MakeFinalizeProcess<TransformSimilaritySatisfiesExpr>));
	c.push_back(GrammarChange::AddRule("SimilarityCompatUsing <- 'USING' QualifiedName"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityCompatExpr <- 'SIMILARITY' 'COMPAT' PrefixExpression 'FOR' PrefixExpression 'IN' PrefixExpression "
	    "SimilarityCompatUsing?",
	    MakeFinalizeProcess<TransformSimilarityCompatExpr>));
	c.push_back(GrammarChange::AddRule("SimilarityMinhashSeedOpt <- ',' 'SEED' PrefixExpression"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityMinhashExpr <- 'SIMILARITY' 'MINHASH' PrefixExpression Parens('HASHES' PrefixExpression SimilarityMinhashSeedOpt?)",
	    MakeFinalizeProcess<TransformSimilarityMinhashExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityLshBandsExpr <- 'SIMILARITY' 'LSH' 'BANDS' PrefixExpression Parens('BANDS' PrefixExpression)",
	    MakeFinalizeProcess<TransformSimilarityLshBandsExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityTreeMultisetExpr <- 'SIMILARITY' 'TREE' 'MULTISET' PrefixExpression",
	    MakeFinalizeProcess<TransformSimilarityTreeMultisetExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityTreeFromJsonExpr <- 'SIMILARITY' 'TREE' 'FROM' 'JSON' PrefixExpression SimilarityJsonTreeOpt*",
	    MakeFinalizeProcess<TransformSimilarityTreeFromJsonExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityComponentsExpr <- 'SIMILARITY' 'COMPONENTS' PrefixExpression",
	    MakeFinalizeProcess<TransformSimilarityComponentsExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityFuseField <- ('STRUCTURAL' / 'TEXTUAL' / 'TRANSACTIONAL') PrefixExpression"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityFuseExprPos <- 'SIMILARITY' 'FUSE' Parens(List(SimilarityFuseField)) 'WEIGHTS' Parens(List(Expression))",
	    MakeFinalizeProcess<TransformSimilarityFusePosExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityFuseExprNamed <- 'SIMILARITY' 'FUSE' Parens(List(SimilarityFuseField)) 'WEIGHTS' "
	    "Parens(List(SimilarityFuseField))",
	    MakeFinalizeProcess<TransformSimilarityFuseNamedExpr>));
	c.push_back(GrammarChange::AddRule("SimilarityEmbedConfigOpt <- 'CONFIG' BaseExpression"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityEmbedUsingOpt <- 'USING' BaseExpression SimilarityEmbedConfigOpt?"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityEmbedScalarExpr <- 'SIMILARITY' 'EMBED' BaseExpression SimilarityEmbedUsingOpt?",
	    MakeFinalizeProcess<TransformSimilarityEmbedScalarExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilaritySemanticKeyExpr <- 'SIMILARITY' 'SEMANTIC' 'KEY' BaseExpression ('KEEP' 'VERSION')?",
	    MakeFinalizeProcess<TransformSimilaritySemanticKeyExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityAasB64UrlExpr <- 'SIMILARITY' 'AAS' 'B64URL' BaseExpression",
	    MakeFinalizeProcess<TransformSimilarityAasB64UrlExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityAasParseExpr <- 'SIMILARITY' 'AAS' 'PARSE' BaseExpression SimilarityAasFileOpt*",
	    MakeFinalizeProcess<TransformSimilarityAasParseExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityAasIssuesExpr <- 'SIMILARITY' 'AAS' 'ISSUES' 'OF' BaseExpression SimilarityAasFileOpt*",
	    MakeFinalizeProcess<TransformSimilarityAasIssuesExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityAasQualityExpr <- 'SIMILARITY' 'AAS' 'QUALITY' 'OF' BaseExpression SimilarityAasFileOpt*",
	    MakeFinalizeProcess<TransformSimilarityAasQualityExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityAasHierarchyExpr <- 'SIMILARITY' 'AAS' 'HIERARCHY' 'OF' BaseExpression",
	    MakeFinalizeProcess<TransformSimilarityAasHierarchyExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityAasFromTreesExpr <- 'SIMILARITY' 'AAS' 'FROM' 'TREES' BaseExpression SimilarityCatalogueExprClause?",
	    MakeFinalizeProcess<TransformSimilarityAasFromTreesExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityAasFromCoverageExpr <- 'SIMILARITY' 'AAS' 'FROM' 'COVERAGE' Parens(List(Expression)) "
	    "SimilarityPrefixClause?",
	    MakeFinalizeProcess<TransformSimilarityAasFromCoverageExpr>));

	// Prepend into SingleExpression (least-specific first)
	c.push_back(GrammarChange::PrependChoice("SingleExpression", "SimilarityEmbedScalarExpr"));
	c.push_back(GrammarChange::PrependChoice("SingleExpression", "SimilarityComponentsExpr"));
	c.push_back(GrammarChange::PrependChoice("SingleExpression", "SimilarityFuseExprPos"));
	c.push_back(GrammarChange::PrependChoice("SingleExpression", "SimilarityFuseExprNamed"));
	c.push_back(GrammarChange::PrependChoice("SingleExpression", "SimilaritySemanticKeyExpr"));
	c.push_back(GrammarChange::PrependChoice("SingleExpression", "SimilarityLshBandsExpr"));
	c.push_back(GrammarChange::PrependChoice("SingleExpression", "SimilarityMinhashExpr"));
	c.push_back(GrammarChange::PrependChoice("SingleExpression", "SimilarityCompatExpr"));
	c.push_back(GrammarChange::PrependChoice("SingleExpression", "SimilaritySatisfiesExpr"));
	c.push_back(GrammarChange::PrependChoice("SingleExpression", "SimilarityNormalizeExpr"));
	c.push_back(GrammarChange::PrependChoice("SingleExpression", "SimilarityQuantityExpr"));
	c.push_back(GrammarChange::PrependChoice("SingleExpression", "SimilarityScoreExpr"));
	c.push_back(GrammarChange::PrependChoice("SingleExpression", "SimilarityTreeMultisetExpr"));
	c.push_back(GrammarChange::PrependChoice("SingleExpression", "SimilarityTreeFromJsonExpr"));
	c.push_back(GrammarChange::PrependChoice("SingleExpression", "SimilarityAasB64UrlExpr"));
	c.push_back(GrammarChange::PrependChoice("SingleExpression", "SimilarityAasParseExpr"));
	c.push_back(GrammarChange::PrependChoice("SingleExpression", "SimilarityAasIssuesExpr"));
	c.push_back(GrammarChange::PrependChoice("SingleExpression", "SimilarityAasQualityExpr"));
	c.push_back(GrammarChange::PrependChoice("SingleExpression", "SimilarityAasHierarchyExpr"));
	c.push_back(GrammarChange::PrependChoice("SingleExpression", "SimilarityAasFromTreesExpr"));
	c.push_back(GrammarChange::PrependChoice("SingleExpression", "SimilarityAasFromCoverageExpr"));

	//----------------------------------------------------------------------//
	// Tier 2: Material Similarity, Lifecycle & BOM (SelectAtom)
	//----------------------------------------------------------------------//
	c.push_back(GrammarChange::AddRule("SimilaritySearchAlgoJaccard <- 'JACCARD'"));
	c.push_back(GrammarChange::AddRule("SimilaritySearchAlgoContainment <- 'CONTAINMENT'"));
	c.push_back(GrammarChange::AddRule("SimilaritySearchAlgoWl <- 'WL' 'KERNEL' Parens('DEPTH' PrefixExpression)?"));
	c.push_back(GrammarChange::AddRule(
	    "SimilaritySearchAlgo <- SimilaritySearchAlgoWl / SimilaritySearchAlgoContainment / SimilaritySearchAlgoJaccard"));

	c.push_back(GrammarChange::AddRule("SimilaritySearchUsingClause <- 'USING' SimilaritySearchAlgo"));
	c.push_back(GrammarChange::AddRule(
	    "SimilaritySearchOpt <- SimilarityInTableClause / SimilaritySearchUsingClause / SimilarityTopClause / "
	    "SimilarityWithOptions"));
	c.push_back(GrammarChange::AddRule(
	    "SimilaritySearchSingle <- 'SIMILARITY' 'SEARCH' SimilaritySqlFlag? BaseExpression SimilaritySearchOpt*",
	    MakeFinalizeProcess<TransformSimilaritySearchSingleExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilaritySearchBatch <- 'SIMILARITY' 'SEARCH' SimilaritySqlFlag? 'FROM' QualifiedName SimilaritySearchOpt*",
	    MakeFinalizeProcess<TransformSimilaritySearchBatchExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityPredecessorsOpt <- SimilarityInTableClause / SimilarityMovementsClause / SimilarityWithOptions"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityPredecessorsSingle <- 'SIMILARITY' 'PREDECESSORS' SimilaritySqlFlag? 'OF' BaseExpression "
	    "SimilarityPredecessorsOpt*",
	    MakeFinalizeProcess<TransformSimilarityPredecessorsSingleExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityPredecessorsBatch <- 'SIMILARITY' 'PREDECESSORS' SimilaritySqlFlag? 'OF'? 'FROM' QualifiedName "
	    "SimilarityPredecessorsOpt*",
	    MakeFinalizeProcess<TransformSimilarityPredecessorsBatchExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityAnalogsOpt <- SimilarityInTableClause / SimilarityMovementsClause / SimilarityTopClause / "
	    "SimilarityWithOptions"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityAnalogsSingle <- 'SIMILARITY' 'ANALOGS' SimilaritySqlFlag? 'OF' BaseExpression "
	    "SimilarityAnalogsOpt*",
	    MakeFinalizeProcess<TransformSimilarityAnalogsSingleExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityAnalogsBatch <- 'SIMILARITY' 'ANALOGS' SimilaritySqlFlag? 'OF'? 'FROM' QualifiedName "
	    "SimilarityAnalogsOpt*",
	    MakeFinalizeProcess<TransformSimilarityAnalogsBatchExpr>));

	c.push_back(GrammarChange::AddRule("SimilarityBomFromPair <- 'FROM' QualifiedName ',' QualifiedName"));
	c.push_back(GrammarChange::AddRule("SimilarityBomExplodeOpt <- SimilarityDepthClause / SimilarityBomFromPair"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityBomExplode <- 'SIMILARITY'? 'BOM' SimilaritySqlFlag? 'EXPLODE' BaseExpression "
	    "SimilarityBomExplodeOpt*",
	    MakeFinalizeProcess<TransformSimilarityBomExplodeExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityBomWhereUsed <- 'SIMILARITY'? 'BOM' SimilaritySqlFlag? 'WHERE' 'USED' BaseExpression "
	    "SimilarityBomFromPair?",
	    MakeFinalizeProcess<TransformSimilarityBomWhereUsedExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityBomCommon <- 'SIMILARITY'? 'BOM' SimilaritySqlFlag? 'COMMON' BaseExpression 'AND' BaseExpression "
	    "SimilarityBomFromPair?",
	    MakeFinalizeProcess<TransformSimilarityBomCommonExpr>));
	c.push_back(GrammarChange::AddRule("SimilarityBomDepthInOpt <- SimilarityDepthClause / SimilarityInTableClause"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityBomNeighborhoodOrFingerprint <- 'SIMILARITY'? 'BOM' SimilaritySqlFlag? ('NEIGHBORHOOD' / 'FINGERPRINT') "
	    "BaseExpression SimilarityBomDepthInOpt*",
	    MakeFinalizeProcess<TransformSimilarityBomNeighborhoodOrFingerprintExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityBomComponents <- 'SIMILARITY'? 'BOM' SimilaritySqlFlag? 'COMPONENTS' SimilarityFromTable? "
	    "SimilarityForListClause?",
	    MakeFinalizeProcess<TransformSimilarityBomComponentsExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityBomGraph <- 'SIMILARITY'? 'BOM' SimilaritySqlFlag? 'GRAPH' SimilaritySourceClause?",
	    MakeFinalizeProcess<TransformSimilarityBomGraphExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityBomConvertToItems <- 'SIMILARITY'? 'BOM' SimilaritySqlFlag? 'CONVERT' QualifiedName ',' QualifiedName "
	    "'TO' 'ITEMS'",
	    MakeFinalizeProcess<TransformSimilarityBomConvertToItemsExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityBomConvertItems <- 'SIMILARITY'? 'BOM' SimilaritySqlFlag? 'CONVERT' QualifiedName 'TO' "
	    "('MATERIALS' / 'HEADER' / 'COMPONENTS') SimilaritySourceClause?",
	    MakeFinalizeProcess<TransformSimilarityBomConvertItemsExpr>));

	c.push_back(GrammarChange::AddRule("SimilarityWindowClause <- 'WINDOW' PrefixExpression 'DAYS'"));
	c.push_back(GrammarChange::AddRule("SimilarityMinQtyClause <- 'MIN' 'QUANTITY' PrefixExpression"));
	c.push_back(GrammarChange::AddRule("SimilarityMovementsOpt <- SimilarityWindowClause / SimilarityMinQtyClause"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityMovementsAtom <- 'SIMILARITY' 'MOVEMENTS' SimilaritySqlFlag? 'FROM' QualifiedName "
	    "SimilarityMovementsOpt*",
	    MakeFinalizeProcess<TransformSimilarityMovementsAtomExpr>));

	//----------------------------------------------------------------------//
	// Tier 3: Coverage Matching & Property Trees (SelectAtom)
	//----------------------------------------------------------------------//
	c.push_back(GrammarChange::AddRule("SimilarityCoverTversky <- 'TVERSKY' SimilarityTverskyParams?"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityCoverMetric <- 'CONTAINMENT' / 'JACCARD' / SimilarityCoverTversky"));
	c.push_back(GrammarChange::AddRule("SimilarityCoverUsingMetric <- 'USING' SimilarityCoverMetric"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityCoverEntityOrFeatures <- 'SIMILARITY'? 'COVER' SimilaritySqlFlag? ('ENTITY' / 'FEATURES') "
	    "BaseExpression 'IN' QualifiedName SimilarityEntityColMap? SimilarityCoverUsingMetric? SimilarityTopClause? "
	    "SimilarityWithOptions?",
	    MakeFinalizeProcess<TransformSimilarityCoverEntityOrFeaturesExpr>));

	c.push_back(GrammarChange::AddRule("SimilarityLshBandsOpt <- Parens('BANDS' QualifiedName)"));
	c.push_back(GrammarChange::AddRule("SimilarityLshThresholdOpt <- Parens('THRESHOLD' PrefixExpression)"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityCoverLshUsing <- 'USING' 'LSH' ('CONTAINMENT' / 'JACCARD') SimilarityLshThresholdOpt?"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityCoverLshOpt <- SimilarityLshBandsOpt / SimilarityCoverLshUsing / SimilarityTopClause"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityCoverLsh <- 'SIMILARITY'? 'COVER' SimilaritySqlFlag? 'FROM' QualifiedName 'IN' 'INDEX' QualifiedName "
	    "SimilarityCoverLshOpt*",
	    MakeFinalizeProcess<TransformSimilarityCoverLshExpr>));

	c.push_back(GrammarChange::AddRule(
	    "SimilarityCoverFromClause <- 'FROM' QualifiedName SimilarityTreeTableOpts?"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityCoverAgainstClause <- 'AGAINST' QualifiedName SimilarityTreeTableOpts?"));
	c.push_back(GrammarChange::AddRule("SimilarityCoverCandidatesClause <- 'CANDIDATES' Parens(List(Expression))"));
	c.push_back(GrammarChange::AddRule("SimilarityCoverIndexClause <- 'INDEX' QualifiedName"));
	c.push_back(GrammarChange::AddRule("SimilarityCoverOverridesClause <- 'OVERRIDES' QualifiedName"));
	c.push_back(GrammarChange::AddRule("SimilarityCoverLabelsMode <- 'SOFT' / 'HARD'"));
	c.push_back(GrammarChange::AddRule("SimilarityCoverLabelsClause <- 'LABELS' QualifiedName SimilarityCoverLabelsMode?"));
	c.push_back(GrammarChange::AddRule("SimilarityCoverCatalogueClause <- 'CATALOGUE' QualifiedName"));
	c.push_back(GrammarChange::AddRule("SimilarityCoverRulesClause <- 'RULES' QualifiedName"));
	c.push_back(GrammarChange::AddRule("SimilarityCoverCreditOpt <- Parens('CREDIT' PrefixExpression)"));
	c.push_back(
	    GrammarChange::AddRule("SimilarityCoverHierarchyClause <- 'HIERARCHY' QualifiedName SimilarityCoverCreditOpt?"));
	c.push_back(GrammarChange::AddRule("SimilarityCoverUsingClause <- 'USING' ('RECALL' / 'KERNEL' / 'TRACE' / 'GAPS')"));
	c.push_back(GrammarChange::AddRule("SimilarityFullTraceClause <- 'FULL' 'TRACE'"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityCoverTreesClause <- SimilarityCoverFromClause / SimilarityCoverAgainstClause / "
	    "SimilarityCoverCandidatesClause / SimilarityCoverIndexClause / SimilarityCoverOverridesClause / "
	    "SimilarityCoverLabelsClause / SimilarityCoverCatalogueClause / SimilarityCoverRulesClause / "
	    "SimilarityCoverHierarchyClause / SimilarityCoverUsingClause / SimilarityTopClause / "
	    "SimilarityWithOptions / SimilarityFullTraceClause"));

	c.push_back(GrammarChange::AddRule(
	    "SimilarityCoverTreesSingle <- 'SIMILARITY'? 'COVER' SimilaritySqlFlag? 'TREES' BaseExpression "
	    "SimilarityCoverTreesClause*",
	    MakeFinalizeProcess<TransformSimilarityCoverTreesSingleExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityCoverTreesList <- 'SIMILARITY'? 'COVER' SimilaritySqlFlag? 'TREES' Parens(List(Expression)) "
	    "SimilarityCoverTreesClause*",
	    MakeFinalizeProcess<TransformSimilarityCoverTreesListExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityGapsSingle <- 'SIMILARITY' 'GAPS' SimilaritySqlFlag? BaseExpression SimilarityCoverTreesClause*",
	    MakeFinalizeProcess<TransformSimilarityGapsSingleExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityGapsList <- 'SIMILARITY' 'GAPS' SimilaritySqlFlag? Parens(List(Expression)) "
	    "SimilarityCoverTreesClause*",
	    MakeFinalizeProcess<TransformSimilarityGapsListExpr>));

	c.push_back(GrammarChange::AddRule(
	    "SimilarityTreesFromJsonTable <- 'SIMILARITY' 'TREES' SimilaritySqlFlag? 'FROM' 'JSON' SimilarityTableColRef "
	    "SimilarityJsonTreeOpt* SimilarityTreeAsClause?",
	    MakeFinalizeProcess<TransformSimilarityTreesFromJsonTableExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityTreesFromJsonGlob <- 'SIMILARITY' 'TREES' SimilaritySqlFlag? 'FROM' 'JSON' StringLiteral "
	    "SimilarityJsonTreeOpt* SimilarityTreeAsClause?",
	    MakeFinalizeProcess<TransformSimilarityTreesFromJsonGlobExpr>));
	c.push_back(GrammarChange::AddRule("SimilarityTreesAttrsParens <- Parens('ATTRS' QualifiedName)"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityTreesInspect <- 'SIMILARITY' 'TREES' SimilaritySqlFlag? ('VALIDATE' / 'ANCHORS' / 'MULTISET') "
	    "QualifiedName SimilarityTreesAttrsParens? SimilarityForListClause? SimilarityWithOptions?",
	    MakeFinalizeProcess<TransformSimilarityTreesInspectExpr>));

	//----------------------------------------------------------------------//
	// Tier 4: Classification & Vocabulary Review (SelectAtom)
	//----------------------------------------------------------------------//
	c.push_back(GrammarChange::AddRule("SimilarityClassifyUsing <- SimilarityUsingMode"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityClassifyOpt <- SimilarityClassifyUsing / SimilarityTopClause / SimilarityWithOptions"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityClassifyAtom <- 'SIMILARITY' 'CLASSIFY' SimilaritySqlFlag? QualifiedName 'TO' 'CATALOGUE' "
	    "QualifiedName SimilarityClassifyOpt*",
	    MakeFinalizeProcess<TransformSimilarityClassifyAtomExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityFloorAtom <- 'SIMILARITY' 'FLOOR' SimilaritySqlFlag? 'ON' SimilarityTableColRef SimilarityWithOptions?",
	    MakeFinalizeProcess<TransformSimilarityFloorAtomExpr>));
	c.push_back(GrammarChange::AddRule("SimilarityOverridesClause <- 'OVERRIDES' QualifiedName"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityReviewQueue <- 'SIMILARITY' 'REVIEW' SimilaritySqlFlag? 'QUEUE' 'ON' QualifiedName "
	    "'DECISIONS' QualifiedName SimilarityOverridesClause? SimilarityWithOptions?",
	    MakeFinalizeProcess<TransformSimilarityReviewQueueExpr>));
	c.push_back(GrammarChange::AddRule("SimilarityReviewApplyTo <- 'TO' QualifiedName"));
	c.push_back(GrammarChange::AddRule("SimilarityReviewApplyFresh <- 'FRESH'"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityReviewApplyTarget <- SimilarityReviewApplyTo / SimilarityReviewApplyFresh"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityReviewApply <- 'SIMILARITY' 'REVIEW' SimilaritySqlFlag? 'APPLY' QualifiedName "
	    "SimilarityReviewApplyTarget?",
	    MakeFinalizeProcess<TransformSimilarityReviewApplyExpr>));
	c.push_back(GrammarChange::AddRule("SimilarityThresholdClause <- 'THRESHOLD' PrefixExpression"));
	c.push_back(GrammarChange::AddRule("SimilarityShareClause <- 'SHARE' PrefixExpression"));
	c.push_back(GrammarChange::AddRule("SimilarityTextsClause <- 'TEXTS' QualifiedName"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityReviewUncertainOpt <- SimilarityThresholdClause / SimilarityShareClause / SimilarityTextsClause / "
	    "SimilarityCatalogueTableClause / SimilarityTopClause"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityReviewUncertain <- 'SIMILARITY' 'REVIEW' SimilaritySqlFlag? 'UNCERTAIN' QualifiedName "
	    "SimilarityReviewUncertainOpt* SimilarityWithOptions?",
	    MakeFinalizeProcess<TransformSimilarityReviewUncertainExpr>));

	//----------------------------------------------------------------------//
	// Tier 5: Evaluation, Fit, LSH Index & Clustering (SelectAtom)
	//----------------------------------------------------------------------//
	c.push_back(GrammarChange::AddRule("SimilarityAtKClause <- 'AT' 'K' Parens(List(Expression))"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityEvalRanking <- 'SIMILARITY' 'EVALUATE' SimilaritySqlFlag? 'RANKING' QualifiedName 'AGAINST' "
	    "QualifiedName SimilarityAtKClause? SimilarityWithOptions?",
	    MakeFinalizeProcess<TransformSimilarityEvalRankingExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityEvalCalibration <- 'SIMILARITY' 'EVALUATE' SimilaritySqlFlag? 'CALIBRATION' QualifiedName 'AGAINST' "
	    "QualifiedName SimilarityWithOptions?",
	    MakeFinalizeProcess<TransformSimilarityEvalCalibrationExpr>));
	c.push_back(GrammarChange::AddRule("SimilarityPrecisionClause <- 'PRECISION' PrefixExpression"));
	c.push_back(GrammarChange::AddRule("SimilarityGoodClause <- 'GOOD' PrefixExpression"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityEvalThresholdOpt <- SimilarityPrecisionClause / SimilarityGoodClause / SimilarityWithOptions"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityEvalThreshold <- 'SIMILARITY' 'EVALUATE' SimilaritySqlFlag? 'THRESHOLD' QualifiedName 'AGAINST' "
	    "QualifiedName SimilarityEvalThresholdOpt*",
	    MakeFinalizeProcess<TransformSimilarityEvalThresholdExpr>));
	c.push_back(GrammarChange::AddRule("SimilarityMetricsClause <- 'METRICS' Parens(List(ColLabelOrString))"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityEvalBootstrap <- 'SIMILARITY' 'EVALUATE' SimilaritySqlFlag? 'BOOTSTRAP' QualifiedName 'BY' "
	    "ColLabelOrString SimilarityMetricsClause? SimilarityWithOptions?",
	    MakeFinalizeProcess<TransformSimilarityEvalBootstrapExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityFitWeightsClause <- SimilarityCoverFromClause / SimilarityCoverAgainstClause / "
	    "SimilarityCoverOverridesClause / SimilarityCoverLabelsClause / SimilarityCoverCatalogueClause / "
	    "SimilarityCoverRulesClause / SimilarityCoverHierarchyClause / SimilarityWithOptions"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityFitWeights <- 'SIMILARITY' 'FIT' SimilaritySqlFlag? 'COVERAGE' 'WEIGHTS' 'ON' QualifiedName "
	    "SimilarityFitWeightsClause*",
	    MakeFinalizeProcess<TransformSimilarityFitWeightsExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityIndexMinhash <- 'SIMILARITY' 'INDEX' SimilaritySqlFlag? 'MINHASH' 'ON' QualifiedName "
	    "SimilarityEntityColMap? SimilarityWithOptions?",
	    MakeFinalizeProcess<TransformSimilarityIndexMinhashExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityIndexBands <- 'SIMILARITY' 'INDEX' SimilaritySqlFlag? 'BANDS' 'ON' QualifiedName",
	    MakeFinalizeProcess<TransformSimilarityIndexBandsExpr>));
	c.push_back(GrammarChange::AddRule("SimilarityClusterScoreOpt <- ',' 'SCORE' ColLabelOrString"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityClusterCols <- Parens(ColLabelOrString ',' ColLabelOrString SimilarityClusterScoreOpt?)"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityClusterOpt <- SimilarityClusterCols / SimilarityThresholdClause / SimilarityWithOptions"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityClusterAtom <- 'SIMILARITY' 'CLUSTER' SimilaritySqlFlag? QualifiedName SimilarityClusterOpt*",
	    MakeFinalizeProcess<TransformSimilarityClusterAtomExpr>));

	//----------------------------------------------------------------------//
	// Tier 6: AAS Pipelines & Capability Search (SelectAtom)
	//----------------------------------------------------------------------//
	c.push_back(GrammarChange::AddRule(
	    "SimilarityAasTreesGlob <- 'SIMILARITY'? 'AAS' SimilaritySqlFlag? 'TREES' 'FROM' BaseExpression "
	    "SimilarityAasFileOpt* SimilarityTreeAsClause?",
	    MakeFinalizeProcess<TransformSimilarityAasTreesGlobExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityAasTreesTable <- 'SIMILARITY'? 'AAS' SimilaritySqlFlag? 'TREES' 'FROM' 'TABLE' SimilarityTableColRef "
	    "SimilarityAasFileOpt* SimilarityTreeAsClause?",
	    MakeFinalizeProcess<TransformSimilarityAasTreesTableExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityAasIssuesOrQualityGlob <- 'SIMILARITY'? 'AAS' SimilaritySqlFlag? ('ISSUES' / 'QUALITY') 'FROM' "
	    "BaseExpression SimilarityAasFileOpt*",
	    MakeFinalizeProcess<TransformSimilarityAasIssuesOrQualityGlobExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityAasIssuesOrQualityTable <- 'SIMILARITY'? 'AAS' SimilaritySqlFlag? ('ISSUES' / 'QUALITY') 'FROM' "
	    "'TABLE' SimilarityTableColRef SimilarityAasFileOpt*",
	    MakeFinalizeProcess<TransformSimilarityAasIssuesOrQualityTableExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityAasHierarchyGlob <- 'SIMILARITY'? 'AAS' SimilaritySqlFlag? 'HIERARCHY' 'FROM' BaseExpression",
	    MakeFinalizeProcess<TransformSimilarityAasHierarchyGlobExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityAasHierarchyTable <- 'SIMILARITY'? 'AAS' SimilaritySqlFlag? 'HIERARCHY' 'FROM' 'TABLE' SimilarityTableColRef",
	    MakeFinalizeProcess<TransformSimilarityAasHierarchyTableExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityAasFindOpt <- SimilarityLangClause / SimilarityUnitsClause / SimilarityInTableClause / "
	    "SimilarityWithOptions"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityAasFind <- 'SIMILARITY'? 'AAS' SimilaritySqlFlag? 'FIND' PrefixExpression 'SATISFYING' PrefixExpression "
	    "SimilarityAasFindOpt*",
	    MakeFinalizeProcess<TransformSimilarityAasFindExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityAasExportTarget <- QualifiedName SimilarityTreesAttrsParens?"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityAasExportCatalogueOnly <- 'SIMILARITY'? 'AAS' SimilaritySqlFlag? 'EXPORT' "
	    "SimilarityCatalogueTableClause SimilarityForListClause? SimilarityWithOptions?",
	    MakeFinalizeProcess<TransformSimilarityAasExportCatalogueOnlyExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityAasExport <- 'SIMILARITY'? 'AAS' SimilaritySqlFlag? 'EXPORT' SimilarityAasExportTarget? "
	    "SimilarityCatalogueTableClause? SimilarityForListClause? SimilarityWithOptions?",
	    MakeFinalizeProcess<TransformSimilarityAasExportExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityAasCoverageResult <- 'SIMILARITY'? 'AAS' SimilaritySqlFlag? 'COVERAGE' 'RESULT' 'FROM' QualifiedName "
	    "SimilarityPrefixClause?",
	    MakeFinalizeProcess<TransformSimilarityAasCoverageResultExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityAasSuggestSemanticId <- 'SIMILARITY'? 'AAS' SimilaritySqlFlag? 'SUGGEST' 'SEMANTIC' 'ID' 'FOR' "
	    "QualifiedName 'FROM' QualifiedName SimilarityUsingMode? SimilarityWithOptions?",
	    MakeFinalizeProcess<TransformSimilarityAasSuggestSemanticIdExpr>));

	//----------------------------------------------------------------------//
	// Tier 7: ERP, Embeddings & Introspection
	//----------------------------------------------------------------------//
	c.push_back(GrammarChange::AddRule("SimilaritySapStasOpt <- ',' 'STAS' QualifiedName"));
	c.push_back(GrammarChange::AddRule("SimilarityUsageClause <- 'USAGE' BaseExpression"));
	c.push_back(GrammarChange::AddRule("SimilarityAlternativeClause <- 'ALTERNATIVE' BaseExpression"));
	c.push_back(GrammarChange::AddRule(
	    "SimilaritySapBomOpt <- SimilarityAsOfClause / SimilarityUsageClause / SimilarityAlternativeClause / "
	    "SimilarityWithOptions"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityErpSapBom <- 'SIMILARITY' 'ERP' SimilaritySqlFlag? 'SAP' 'BOM' 'FROM' "
	    "Parens(QualifiedName ',' QualifiedName ',' QualifiedName SimilaritySapStasOpt?) SimilaritySapBomOpt*",
	    MakeFinalizeProcess<TransformSimilarityErpSapBomExpr>));
	c.push_back(GrammarChange::AddRule("SimilaritySapDescOpt <- 'DESC' QualifiedName SimilarityLangClause?"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityErpSapMaterials <- 'SIMILARITY' 'ERP' SimilaritySqlFlag? 'SAP' 'MATERIALS' 'FROM' QualifiedName "
	    "SimilaritySapDescOpt? SimilarityWithOptions?",
	    MakeFinalizeProcess<TransformSimilarityErpSapMaterialsExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityErpSapDescriptions <- 'SIMILARITY' 'ERP' SimilaritySqlFlag? 'SAP' 'DESCRIPTIONS' 'FROM' QualifiedName "
	    "SimilarityLangClause?",
	    MakeFinalizeProcess<TransformSimilarityErpSapDescriptionsExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityErpD365Materials <- 'SIMILARITY' 'ERP' SimilaritySqlFlag? 'D365' 'MATERIALS' 'FROM' QualifiedName "
	    "SimilarityWithOptions?",
	    MakeFinalizeProcess<TransformSimilarityErpD365MaterialsExpr>));
	c.push_back(GrammarChange::AddRule("SimilarityD365TableOpt <- ('BOMTABLE' / 'TABLE') QualifiedName"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityErpD365BomHeaderOpt <- SimilarityD365TableOpt / SimilarityAsOfClause / SimilarityWithOptions"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityErpD365BomHeader <- 'SIMILARITY' 'ERP' SimilaritySqlFlag? 'D365' 'BOM' 'HEADER' 'FROM' QualifiedName "
	    "SimilarityErpD365BomHeaderOpt*",
	    MakeFinalizeProcess<TransformSimilarityErpD365BomHeaderExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityErpD365BomComponentsOpt <- SimilarityAsOfClause / SimilarityWithOptions"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityErpD365BomComponents <- 'SIMILARITY' 'ERP' SimilaritySqlFlag? 'D365' 'BOM' 'COMPONENTS' 'FROM' "
	    "QualifiedName 'VERSION' QualifiedName SimilarityErpD365BomComponentsOpt*",
	    MakeFinalizeProcess<TransformSimilarityErpD365BomComponentsExpr>));

	c.push_back(GrammarChange::AddRule("SimilarityEmbedJaccardAs <- 'AS' ('VECTORS' / 'ROWS')"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityEmbedJaccard <- 'SIMILARITY' 'EMBED' SimilaritySqlFlag? 'JACCARD' 'FROM' QualifiedName "
	    "SimilarityEmbedJaccardAs?",
	    MakeFinalizeProcess<TransformSimilarityEmbedJaccardExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityEmbedTransactional <- 'SIMILARITY' 'EMBED' SimilaritySqlFlag? 'TRANSACTIONAL' 'FROM' QualifiedName "
	    "SimilarityWithOptions?",
	    MakeFinalizeProcess<TransformSimilarityEmbedTransactionalExpr>));
	c.push_back(GrammarChange::AddRule("SimilarityEmbedUsingProvider <- 'USING' BaseExpression"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityEmbedTextualOpt <- SimilarityLangClause / SimilarityEmbedUsingProvider / SimilarityWithOptions"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityEmbedTextual <- 'SIMILARITY' 'EMBED' SimilaritySqlFlag? 'TEXTUAL' 'FROM' QualifiedName "
	    "SimilarityEmbedTextualOpt*",
	    MakeFinalizeProcess<TransformSimilarityEmbedTextualExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityEmbedFusedWeightsOpt <- 'WEIGHTS' Parens(List(SimilarityFuseField))"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityEmbedFused <- 'SIMILARITY' 'EMBED' SimilaritySqlFlag? 'FUSED' SimilarityEmbedFusedWeightsOpt?",
	    MakeFinalizeProcess<TransformSimilarityEmbedFusedExpr>));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityEmbedTsFeatures <- 'SIMILARITY' 'EMBED' SimilaritySqlFlag? 'TS' 'FEATURES' 'FROM' QualifiedName "
	    "SimilarityWithOptions?",
	    MakeFinalizeProcess<TransformSimilarityEmbedTsFeaturesExpr>));
	c.push_back(GrammarChange::AddRule("SimilarityDomainOnlyClause <- 'DOMAIN' 'ONLY'"));
	c.push_back(GrammarChange::AddRule(
	    "SimilarityEmbedStatistics <- 'SIMILARITY' 'EMBED' SimilaritySqlFlag? 'STATISTICS' 'FROM' QualifiedName "
	    "SimilarityDomainOnlyClause? SimilarityWithOptions?",
	    MakeFinalizeProcess<TransformSimilarityEmbedStatisticsExpr>));

	// Prepend all SelectAtom rules (least-specific first so most-specific tries first)
	// Tier 7
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityEmbedStatistics"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityEmbedTsFeatures"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityEmbedFused"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityEmbedTextual"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityEmbedTransactional"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityEmbedJaccard"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityErpD365BomComponents"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityErpD365BomHeader"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityErpD365Materials"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityErpSapDescriptions"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityErpSapMaterials"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityErpSapBom"));
	// Tier 6 (TABLE forms prepended after glob BaseExpression forms so TABLE tries first)
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityAasSuggestSemanticId"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityAasCoverageResult"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityAasExport"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityAasExportCatalogueOnly"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityAasFind"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityAasHierarchyGlob"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityAasHierarchyTable"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityAasIssuesOrQualityGlob"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityAasIssuesOrQualityTable"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityAasTreesGlob"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityAasTreesTable"));
	// Tier 5
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityClusterAtom"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityIndexBands"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityIndexMinhash"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityFitWeights"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityEvalBootstrap"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityEvalThreshold"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityEvalCalibration"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityEvalRanking"));
	// Tier 4
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityReviewUncertain"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityReviewApply"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityReviewQueue"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityFloorAtom"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityClassifyAtom"));
	// Tier 3 (parens list forms prepended after single BaseExpression forms)
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityTreesInspect"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityTreesFromJsonTable"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityTreesFromJsonGlob"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityGapsSingle"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityGapsList"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityCoverTreesSingle"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityCoverTreesList"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityCoverLsh"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityCoverEntityOrFeatures"));
	// Tier 2 (BomConvertToItems after BomConvertItems; Batch FROM forms after Single forms)
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityMovementsAtom"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityBomConvertItems"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityBomConvertToItems"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityBomGraph"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityBomComponents"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityBomNeighborhoodOrFingerprint"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityBomCommon"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityBomWhereUsed"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityBomExplode"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityAnalogsSingle"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityAnalogsBatch"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityPredecessorsSingle"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilarityPredecessorsBatch"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilaritySearchSingle"));
	c.push_back(GrammarChange::PrependChoice("SelectAtom", "SimilaritySearchBatch"));

	// Introspection (DescribeStatement, strictly Similarity*-prefixed)
	c.push_back(GrammarChange::AddRule("SimilarityShowUnits <- 'SHOW' 'SIMILARITY' 'UNITS'",
	                                   MakeFinalizeProcess<TransformSimilarityShowUnitsExpr>));
	c.push_back(GrammarChange::AddRule("SimilarityShowStatistics <- 'SHOW' 'SIMILARITY' 'STATISTICS'",
	                                   MakeFinalizeProcess<TransformSimilarityShowStatisticsExpr>));
	c.push_back(GrammarChange::AddRule("SimilarityShowStatus <- 'SHOW' 'SIMILARITY' 'STATUS'",
	                                   MakeFinalizeProcess<TransformSimilarityShowStatusExpr>));
	c.push_back(GrammarChange::PrependChoice("DescribeStatement", "SimilarityShowUnits"));
	c.push_back(GrammarChange::PrependChoice("DescribeStatement", "SimilarityShowStatistics"));
	c.push_back(GrammarChange::PrependChoice("DescribeStatement", "SimilarityShowStatus"));

	return c;
}

void RegisterSimilarityPegGrammar(DatabaseInstance &db) {
	try {
		GrammarExtension::Register(db, make_shared_ptr<SimilarityGrammarExtension>());
	} catch (const std::exception &ex) {
		if (!IsAlreadyRegisteredException(ex)) {
			throw;
		}
	}
	try {
		DialectExtension::Register(DBConfig::GetConfig(db), make_shared_ptr<SimilarityDialectExtension>());
	} catch (const std::exception &ex) {
		if (!IsAlreadyRegisteredException(ex)) {
			throw;
		}
	}
}

void RegisterSimilarityPegGrammar(ExtensionLoader &loader) {
	RegisterSimilarityPegGrammar(loader.GetDatabaseInstance());
}

bool HasSimilarityPegGrammarSupport() {
	return true;
}

} // namespace anofox
} // namespace duckdb

#else // !ANOFOX_SIMILARITY_HAS_PEG_GRAMMAR

namespace duckdb {
namespace anofox {

void RegisterSimilarityPegGrammar(DatabaseInstance &) {
}

void RegisterSimilarityPegGrammar(ExtensionLoader &) {
}

bool HasSimilarityPegGrammarSupport() {
	return false;
}

} // namespace anofox
} // namespace duckdb

#endif // ANOFOX_SIMILARITY_HAS_PEG_GRAMMAR
