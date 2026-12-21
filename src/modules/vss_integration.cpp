#include "modules/vss_integration.hpp"
#include "duckdb_compat.hpp"
#include "core/named_parameters.hpp"
#include "core/error_handling.hpp"
#include "core/sql_safety.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "telemetry.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"

namespace duckdb {
namespace anofox {

//------------------------------------------------------------------------------
// Helper: Parse SQL to SubqueryRef
//------------------------------------------------------------------------------

static unique_ptr<SubqueryRef> ParseSubquery(const string &query, ClientContext &context, const string &err_msg) {
	auto statements = duckdb_compat::ParseStatements(context, query);
	if (statements.size() != 1 || statements[0]->type != StatementType::SELECT_STATEMENT) {
		throw ParserException(err_msg);
	}
	auto &select_stmt = statements[0]->Cast<SelectStatement>();
	auto new_stmt = make_uniq<SelectStatement>();
	new_stmt->node = std::move(select_stmt.node);
	return make_uniq<SubqueryRef>(std::move(new_stmt));
}

//------------------------------------------------------------------------------
// VSS Extension Initialization
//------------------------------------------------------------------------------

void InitializeVSSIntegration(Connection &conn) {
	// Best-effort loading strategy for restricted/offline environments:
	// 1) Try loading an already-installed extension.
	// 2) If it is missing locally, try installing from repository, then load again.
	// All steps are optional to avoid hard-failing extension load.
	auto vss_result = conn.Query("LOAD vss;");
	if (vss_result->HasError()) {
		CheckQueryResult(vss_result, "load VSS extension", FailureMode::OPTIONAL);

		const auto error = StringUtil::Lower(vss_result->GetError());
		if (error.find("not found") != string::npos || error.find("no such file") != string::npos) {
			auto install_result = conn.Query("INSTALL vss;");
			CheckQueryResult(install_result, "install VSS extension", FailureMode::OPTIONAL);
			if (!install_result->HasError()) {
				vss_result = conn.Query("LOAD vss;");
				CheckQueryResult(vss_result, "load VSS extension after install", FailureMode::OPTIONAL);
			}
		}
	}

	// HNSW persistence is experimental - continue if unavailable
	vss_result = conn.Query("SET hnsw_enable_experimental_persistence = true;");
	CheckQueryResult(vss_result, "enable HNSW persistence", FailureMode::OPTIONAL);
}

bool CreateEmbeddingTables(Connection &conn) {
	// the system catalog macros (current_schema()) are not bound yet while the extension loads
	bool existed = false;
	try {
		existed = conn.TableInfo("material_embeddings") != nullptr;
	} catch (std::exception &) {
	}
	// Create main embeddings table with Phase 3 schema (structural + textual + transactional)
	auto schema_result = conn.Query(R"(
		CREATE TABLE IF NOT EXISTS material_embeddings (
			material_id VARCHAR PRIMARY KEY,
			jaccard_embedding FLOAT[128],
			structural_embedding FLOAT[256],
			textual_embedding FLOAT[384],
			transactional_embedding FLOAT[128],
			combined_embedding FLOAT[768],
			updated_at TIMESTAMP DEFAULT NULL,
			num_components INTEGER
		)
	)");
	CheckQueryResult(schema_result, "create material_embeddings table", FailureMode::OPTIONAL);

	// Create statistics table for transactional embedding normalization (Phase 2A)
	auto stats_result = conn.Query(R"(
		CREATE TABLE IF NOT EXISTS transactional_embedding_statistics (
			feature_name VARCHAR PRIMARY KEY,
			feature_index INTEGER,
			feature_category VARCHAR,
			mean_value DOUBLE,
			std_value DOUBLE,
			min_value DOUBLE,
			max_value DOUBLE,
			num_samples INTEGER,
			updated_at TIMESTAMP DEFAULT NULL,
			version INTEGER DEFAULT 1
		)
	)");
	CheckQueryResult(stats_result, "create transactional_embedding_statistics table", FailureMode::OPTIONAL);

	// Create feature mapping table for transactional embeddings (Phase 2A)
	auto mapping_result = conn.Query(R"(
		CREATE TABLE IF NOT EXISTS transactional_feature_mapping (
			feature_index INTEGER PRIMARY KEY,
			feature_name VARCHAR,
			category VARCHAR,
			description VARCHAR,
			is_advanced BOOLEAN DEFAULT FALSE,
			created_at TIMESTAMP DEFAULT NULL
		)
	)");
	CheckQueryResult(mapping_result, "create transactional_feature_mapping table", FailureMode::OPTIONAL);

	auto tracking_result = conn.Query(R"(
		CREATE TABLE IF NOT EXISTS material_embeddings_dirty (
			material_id VARCHAR PRIMARY KEY,
			reason VARCHAR,
			marked_at TIMESTAMP DEFAULT NULL
		)
	)");
	CheckQueryResult(tracking_result, "create material_embeddings_dirty table", FailureMode::OPTIONAL);

	// Schema migration: Handle old schema with wl_embedding
	auto migration_check = conn.Query(R"(
		SELECT COUNT(*) FROM information_schema.columns
		WHERE table_name = 'material_embeddings' AND column_name = 'wl_embedding'
	)");
	if (!migration_check || migration_check->HasError()) {
		CheckQueryResult(migration_check, "check wl_embedding migration state", FailureMode::OPTIONAL);
		return !existed;
	}

	if (duckdb_compat::ResultValue(*migration_check, 0, 0).GetValue<int64_t>() > 0) {
		auto migration_result = conn.Query(R"(
			UPDATE material_embeddings
			SET structural_embedding = wl_embedding
			WHERE wl_embedding IS NOT NULL AND structural_embedding IS NULL
		)");
		CheckQueryResult(migration_result, "migrate wl_embedding to structural_embedding", FailureMode::OPTIONAL);

		auto drop_result = conn.Query(R"(
			ALTER TABLE material_embeddings
			DROP COLUMN IF EXISTS wl_embedding
		)");
		CheckQueryResult(drop_result, "drop old wl_embedding column", FailureMode::OPTIONAL);
	}
	return !existed;
}

void CreateHNSWIndexes(Connection &conn) {
	// HNSW indexes are performance optimizations - continue if creation fails

	// NOTE: no HNSW index is built over jaccard_embedding. Those are MinHash values (minimum hashes
	// scaled to [0, 1)); an L2/cosine distance over them does NOT approximate the Jaccard
	// index (MinHash estimates Jaccard via the *rate of equal coordinates*, not vector distance).
	// A vector index there would silently return wrong neighbours. Jaccard similarity search is
	// served exactly and quickly by find_similar_materials_jaccard() instead.

	auto idx_result = conn.Query(R"(
		CREATE INDEX IF NOT EXISTS hnsw_structural_idx ON material_embeddings
		USING HNSW(structural_embedding) WITH (metric = 'l2sq')
	)");
	CheckQueryResult(idx_result, "create structural HNSW index", FailureMode::OPTIONAL);

	idx_result = conn.Query(R"(
		CREATE INDEX IF NOT EXISTS hnsw_textual_idx ON material_embeddings
		USING HNSW(textual_embedding) WITH (metric = 'cosine')
	)");
	CheckQueryResult(idx_result, "create textual HNSW index", FailureMode::OPTIONAL);

	idx_result = conn.Query(R"(
		CREATE INDEX IF NOT EXISTS hnsw_combined_idx ON material_embeddings
		USING HNSW(combined_embedding) WITH (metric = 'cosine')
	)");
	CheckQueryResult(idx_result, "create combined HNSW index", FailureMode::OPTIONAL);

	// (No separate wl_idx: it was a redundant cosine index over structural_embedding, the same
	// column hnsw_structural_idx already covers. Removed to avoid duplicate index maintenance.)
}

//------------------------------------------------------------------------------
// compute_jaccard_embeddings TableFunction
//------------------------------------------------------------------------------

static unique_ptr<TableRef> ComputeJaccardEmbeddingsBindReplace(ClientContext &context, TableFunctionBindInput &input) {
	PostHogTelemetry::Instance().RecordFunctionCall("compute_jaccard_embeddings");

	// Parameters:
	// Named: bom_table (VARCHAR, default 'bom_items')

	string bom_table = "bom_items";

	if (auto value = duckdb_compat::FindNamedParameter(input.named_parameters, "bom_table"); value && !value->IsNull()) {
		bom_table = (*value).GetValue<string>();
	}
	bom_table = ValidateSQLIdentifierPath(bom_table, "bom_table");
	ValidateTableColumns(context, bom_table, {"parent_id", "child_id"}, "bom_table");

	string sql = StringUtil::Format(R"(
		WITH
			material_components AS (
				SELECT
					parent_id AS material_id,
					COUNT(DISTINCT child_id)::INTEGER AS num_components,
					list(DISTINCT child_id ORDER BY child_id) AS components
				FROM query_table(%s)
				-- Ignore NULL parent/child rows: a stray NULL child would otherwise perturb the
				-- MinHash so two materials with identical real component sets get different vectors.
				WHERE parent_id IS NOT NULL AND child_id IS NOT NULL
				GROUP BY parent_id
			),
			minhash_by_seed AS (
				SELECT
					mc.material_id,
					t.seed,
					-- the minimum hash scaled to [0, 1) as FLOAT, so the 128 values form a FLOAT[128]
					-- embedding; equal positions estimate Jaccard (minhash_similarity), not L2/cosine
					LEAST((MIN(HASH(c || ':' || t.seed::VARCHAR))::DOUBLE / 18446744073709551616.0)::FLOAT,
					      0.99999994::FLOAT) AS minhash_value, -- the FLOAT cast can round up to 1.0
					mc.num_components
				FROM material_components mc
				CROSS JOIN generate_series(0, 127) AS t(seed)
				CROSS JOIN UNNEST(mc.components) AS u(c)
				GROUP BY mc.material_id, t.seed, mc.num_components
			)
		SELECT
			material_id,
			seed,
			minhash_value,
			num_components
		FROM minhash_by_seed
		ORDER BY material_id, seed
	)",
	                                QuoteSQLStringLiteral(bom_table));

	return ParseSubquery(sql, context, "Failed to parse compute_jaccard_embeddings query");
}

//------------------------------------------------------------------------------
// check_statistics_freshness TableFunction
//------------------------------------------------------------------------------

static unique_ptr<TableRef> CheckStatisticsFreshnessBindReplace(ClientContext &context, TableFunctionBindInput &input) {
	PostHogTelemetry::Instance().RecordFunctionCall("check_statistics_freshness");

	// No statistics table (a read-only database, where it is not created): report "no statistics".
	if (!TableExists(context, "transactional_embedding_statistics")) {
		return ParseSubquery("SELECT 0::BIGINT AS stat_count, 0::INTEGER AS max_samples, 0::INTEGER AS current_version, "
		                     "NULL::TIMESTAMP AS last_updated, FALSE AS is_fresh",
		                     context, "Failed to parse check_statistics_freshness query");
	}
	string sql = R"(
		SELECT
			COUNT(*) AS stat_count,
			COALESCE(MAX(num_samples), 0) AS max_samples,
			COALESCE(MAX(version), 0) AS current_version,
			MAX(updated_at) AS last_updated,
			(COUNT(*) >= 30
			 AND COALESCE(MAX(updated_at) > CAST(CURRENT_TIMESTAMP AS TIMESTAMP) - INTERVAL '7 days', FALSE)) AS is_fresh
		FROM transactional_embedding_statistics
	)";

	return ParseSubquery(sql, context, "Failed to parse check_statistics_freshness query");
}

//------------------------------------------------------------------------------
// Module Registration
//------------------------------------------------------------------------------

void RegisterEmbeddingFunctions(ExtensionLoader &loader) {
	// compute_jaccard_embeddings
	{
		TableFunction compute_jaccard("compute_jaccard_embeddings", {}, nullptr, nullptr);
		compute_jaccard.bind_replace = ComputeJaccardEmbeddingsBindReplace;
		FunctionDescription desc;
		desc.description = "Computes and RETURNS 128-dimensional MinHash embeddings (one row per material/seed, "
		                   "minhash_value FLOAT in [0, 1)) from BOM component sets; it does not write to "
		                   "material_embeddings: aggregate them in seed order into the FLOAT[128] jaccard_embedding "
		                   "yourself. minhash_similarity of two such arrays estimates the Jaccard index. Each material's embedding is derived from its set of direct child "
		                   "components. Requires bom_table with columns parent_id and child_id.";
		desc.examples    = {"SELECT * FROM compute_jaccard_embeddings();",
		                    "SELECT * FROM compute_jaccard_embeddings(bom_table := 'sap_stpo');"};
		desc.categories  = {"embeddings", "structural"};
		AddDocumentedNamedParameters(compute_jaccard, desc, {}, {{"bom_table", LogicalType::VARCHAR}});
		CreateTableFunctionInfo info(compute_jaccard);
		info.descriptions.push_back(std::move(desc));
		duckdb_compat::NameFunctionsFromDescriptions(info);
		loader.RegisterFunction(std::move(info));
	}

	// check_statistics_freshness
	{
		TableFunction check_freshness("check_statistics_freshness", {}, nullptr, nullptr);
		check_freshness.bind_replace = CheckStatisticsFreshnessBindReplace;

		CreateTableFunctionInfo info(check_freshness);
		FunctionDescription desc;
		desc.description = "Returns a single-row summary of the transactional_embedding_statistics table including "
		                   "stat_count, max_samples, current_version, last_updated, and is_fresh. "
		                   "is_fresh is TRUE when >= 30 statistics rows exist and the newest was updated within 7 days. "
		                   "last_updated is NULL when there are no statistics (also on a read-only database, "
		                   "where the table is not created).";
		desc.examples    = {"SELECT * FROM check_statistics_freshness();"};
		desc.categories  = {"embeddings", "transactional", "diagnostics"};
		info.descriptions.push_back(std::move(desc));
		duckdb_compat::NameFunctionsFromDescriptions(info);
		loader.RegisterFunction(std::move(info));
	}
}

} // namespace anofox
} // namespace duckdb
