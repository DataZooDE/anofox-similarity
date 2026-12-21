#include "modules/quantity.hpp"
#include "modules/coverage_sql.hpp"
#include "modules/aas/semantic_key.hpp"
#include "duckdb_compat.hpp"
#include "duckdb_compat/list_vector.hpp"
#include "duckdb_compat/struct_vector.hpp"
#include "compat_anofox/scalar_bind.hpp"
#include "compat_anofox/macro_doc.hpp"
#include "core/sql_safety.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "telemetry.hpp"
#include "anofox_similarity_banner.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace ddoc = datazoo::doc;

namespace duckdb {
namespace anofox {

namespace {

const double NO_FACTOR = std::numeric_limits<double>::quiet_NaN();

// SI prefixes used by the seed
struct Prefix {
	const char *symbol;
	double factor;
};

void AddPrefixed(vector<UnitDef> &out, const string &base, const string &dimension,
                 std::initializer_list<Prefix> prefixes, std::initializer_list<const char *> base_aliases = {}) {
	out.push_back({base, vector<string>(base_aliases.begin(), base_aliases.end()), dimension, 1.0, 0.0});
	for (auto &p : prefixes) {
		vector<string> aliases;
		string symbol = string(p.symbol) + base;
		if (string(p.symbol) == "µ") {
			aliases.push_back("u" + base);
		}
		out.push_back({symbol, aliases, dimension, p.factor, 0.0});
	}
}

//! UN/ECE Recommendation 20 codes of the seed units (freely published by UNECE). ECLASS unit
//! IRDIs are licensed content and are not shipped; attach them through unit_table (unit_id).
void AttachRec20Codes(vector<UnitDef> &units) {
	static const std::pair<const char *, const char *> CODES[] = {
	    {"m", "MTR"},    {"km", "KMT"},   {"cm", "CMT"},   {"mm", "MMT"},   {"kg", "KGM"},   {"g", "GRM"},
	    {"mg", "MGM"},   {"t", "TNE"},    {"lb", "LBR"},   {"s", "SEC"},    {"min", "MIN"},  {"h", "HUR"},    {"d", "DAY"},
	    {"year", "ANN"}, {"A", "AMP"},    {"mA", "4K"},    {"V", "VLT"},    {"kV", "KVT"},   {"W", "WTT"},
	    {"kW", "KWT"},   {"MW", "MAW"},   {"Ω", "OHM"},    {"Hz", "HTZ"},   {"kHz", "KHZ"},  {"MHz", "MHZ"},
	    {"J", "JOU"},    {"kJ", "KJO"},   {"Wh", "WHR"},   {"kWh", "KWH"},  {"N", "NEW"},    {"N*m", "NU"},
	    {"Pa", "PAL"},   {"kPa", "KPA"},  {"MPa", "MPA"},  {"bar", "BAR"},  {"mbar", "MBR"}, {"psi", "PS"},   {"m/s", "MTS"},
	    {"km/h", "KMH"}, {"m2", "MTK"},   {"cm2", "CMK"},  {"mm2", "MMK"},  {"m3", "MTQ"},   {"l", "LTR"},
	    {"ml", "MLT"},   {"m3/h", "MQH"}, {"K", "KEL"},    {"°C", "CEL"},   {"°F", "FAH"},   {"%", "P1"}};
	for (auto &code : CODES) {
		for (auto &u : units) {
			if (u.symbol == code.first) {
				u.ids.push_back(code.second);
				break;
			}
		}
	}
}

vector<UnitDef> SeedUnits() {
	vector<UnitDef> u;
	// length
	u.push_back({"m", {"M"}, "length", 1.0, 0}); // M, G, KG, MM: SAP unit codes
	u.push_back({"km", {"KM"}, "length", 1e3, 0});
	u.push_back({"cm", {"CM"}, "length", 1e-2, 0});
	u.push_back({"mm", {"MM"}, "length", 1e-3, 0});
	u.push_back({"µm", {"um"}, "length", 1e-6, 0});
	u.push_back({"nm", {}, "length", 1e-9, 0});
	u.push_back({"inch", {"inches", "Zoll", "IN", "\""}, "length", 0.0254, 0}); // "in" only at the end, see UnitAfter
	// mass
	u.push_back({"kg", {"KG"}, "mass", 1.0, 0});
	u.push_back({"g", {"G"}, "mass", 1e-3, 0});
	u.push_back({"mg", {}, "mass", 1e-6, 0});
	u.push_back({"t", {}, "mass", 1e3, 0});
	u.push_back({"lb", {"lbs"}, "mass", 0.45359237, 0});
	// time
	u.push_back({"s", {"sec", "second", "seconds", "Sek", "Sekunde", "Sekunden"}, "time", 1.0, 0});
	u.push_back({"ms", {}, "time", 1e-3, 0});
	u.push_back({"µs", {"us"}, "time", 1e-6, 0});
	u.push_back({"min", {"minute", "minutes", "Minute", "Minuten"}, "time", 60.0, 0});
	u.push_back({"h", {"hour", "hours", "Stunde", "Stunden"}, "time", 3600.0, 0});
	u.push_back({"d", {"day", "days", "Tag", "Tage", "Tagen"}, "time", 86400.0, 0});
	u.push_back({"week", {"weeks", "Woche", "Wochen", "wk"}, "time", 604800.0, 0});
	u.push_back({"month", {"months", "Monat", "Monate", "Monaten"}, "time", 2629746.0, 0});
	u.push_back({"year", {"years", "Jahr", "Jahre", "Jahren"}, "time", 31556952.0, 0});
	// electrical
	AddPrefixed(u, "A", "current", {{"m", 1e-3}, {"µ", 1e-6}, {"k", 1e3}});
	AddPrefixed(u, "V", "voltage", {{"m", 1e-3}, {"µ", 1e-6}, {"k", 1e3}});
	AddPrefixed(u, "W", "power", {{"m", 1e-3}, {"k", 1e3}, {"M", 1e6}});
	AddPrefixed(u, "Ω", "resistance", {{"m", 1e-3}, {"k", 1e3}, {"M", 1e6}}, {"Ohm", "ohm"});
	AddPrefixed(u, "F", "capacitance", {{"m", 1e-3}, {"µ", 1e-6}, {"n", 1e-9}, {"p", 1e-12}});
	AddPrefixed(u, "Hz", "frequency", {{"k", 1e3}, {"M", 1e6}, {"G", 1e9}});
	u.push_back({"rpm", {"U/min", "1/min", "min-1", "RPM"}, "frequency", 1.0 / 60.0, 0});
	// energy
	AddPrefixed(u, "J", "energy", {{"k", 1e3}, {"M", 1e6}});
	u.push_back({"Wh", {}, "energy", 3600.0, 0});
	u.push_back({"kWh", {}, "energy", 3.6e6, 0});
	// mechanics
	AddPrefixed(u, "N", "force", {{"m", 1e-3}, {"k", 1e3}, {"M", 1e6}});
	u.push_back({"N*m", {"N·m", "Nm", "N m"}, "torque", 1.0, 0});
	u.push_back({"kN*m", {"kN·m", "kNm"}, "torque", 1e3, 0});
	AddPrefixed(u, "Pa", "pressure", {{"k", 1e3}, {"M", 1e6}});
	u.push_back({"bar", {}, "pressure", 1e5, 0});
	u.push_back({"mbar", {}, "pressure", 1e2, 0});
	u.push_back({"psi", {"PSI"}, "pressure", 6894.757293168, 0});
	u.push_back({"m/s", {}, "speed", 1.0, 0});
	u.push_back({"mm/s", {}, "speed", 1e-3, 0});
	u.push_back({"cm/s", {}, "speed", 1e-2, 0});
	u.push_back({"km/h", {}, "speed", 1.0 / 3.6, 0});
	u.push_back({"deg", {"°", "Grad"}, "angle", 1.0, 0});
	u.push_back({"rad", {}, "angle", 180.0 / 3.14159265358979323846, 0});
	u.push_back({"m2", {"m²"}, "area", 1.0, 0});
	u.push_back({"cm2", {"cm²"}, "area", 1e-4, 0});
	u.push_back({"mm2", {"mm²"}, "area", 1e-6, 0});
	u.push_back({"m3", {"m³"}, "volume", 1.0, 0});
	u.push_back({"l", {"L", "Liter", "litre", "liter"}, "volume", 1e-3, 0});
	u.push_back({"ml", {"mL"}, "volume", 1e-6, 0});
	u.push_back({"m3/s", {"m³/s"}, "volume_flow", 1.0, 0});
	u.push_back({"m3/h", {"m³/h"}, "volume_flow", 1.0 / 3600.0, 0});
	u.push_back({"l/min", {"L/min"}, "volume_flow", 1e-3 / 60.0, 0});
	u.push_back({"l/h", {"L/h"}, "volume_flow", 1e-3 / 3600.0, 0});
	u.push_back({"kg/m3", {"kg/m³"}, "density", 1.0, 0});
	u.push_back({"g/l", {"g/L"}, "density", 1.0, 0});
	u.push_back({"g/cm3", {"g/cm³"}, "density", 1e3, 0});
	// temperature (affine)
	u.push_back({"K", {}, "temperature", 1.0, 0});
	u.push_back({"°C", {"degC", "℃"}, "temperature", 1.0, 273.15});
	u.push_back({"°F", {"degF", "℉"}, "temperature", 5.0 / 9.0, 273.15 - 32.0 * 5.0 / 9.0});
	// levels and ratios
	u.push_back({"dB(A)", {"dBA", "dB"}, "sound_level", 1.0, 0});
	u.push_back({"%", {"percent", "Prozent"}, "percent", 1.0, 0});
	u.push_back({"ppm", {}, "percent", 1e-4, 0});
	// counts
	u.push_back({"1", {"cycles", "cycle", "Zyklen", "Zyklus", "pcs", "Stück", "ST", "PC", "STK", "Stk", "EA"}, "count", 1.0, 0});
	// data
	u.push_back({"B", {"byte", "bytes"}, "data", 1.0, 0});
	u.push_back({"bit", {"bits"}, "data", 0.125, 0});
	u.push_back({"kB", {}, "data", 1e3, 0});
	u.push_back({"MB", {}, "data", 1e6, 0});
	u.push_back({"GB", {}, "data", 1e9, 0});
	u.push_back({"TB", {}, "data", 1e12, 0});
	u.push_back({"bit/s", {"bps"}, "data_rate", 1.0, 0});
	u.push_back({"kbit/s", {"kbps"}, "data_rate", 1e3, 0});
	u.push_back({"Mbit/s", {"Mbps"}, "data_rate", 1e6, 0});
	u.push_back({"Gbit/s", {"Gbps"}, "data_rate", 1e9, 0});
	// currencies: never converted
	u.push_back({"EUR", {"€", "Euro", "euro"}, "currency", NO_FACTOR, 0});
	u.push_back({"USD", {"$", "US$"}, "currency", NO_FACTOR, 0});
	u.push_back({"GBP", {"£"}, "currency", NO_FACTOR, 0});
	u.push_back({"CHF", {}, "currency", NO_FACTOR, 0});
	u.push_back({"JPY", {"¥"}, "currency", NO_FACTOR, 0});
	u.push_back({"CNY", {"RMB"}, "currency", NO_FACTOR, 0});
	AttachRec20Codes(u);
	return u;
}

bool IsAsciiAlpha(char c) {
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}
bool IsDigit(char c) {
	return c >= '0' && c <= '9';
}
bool AllAlpha(const string &s) {
	return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return IsAsciiAlpha(c); });
}
string AsciiLower(string s) {
	for (auto &c : s) {
		if (c >= 'A' && c <= 'Z') {
			c = char(c - 'A' + 'a');
		}
	}
	return s;
}
//! UTF-8 aware replace-all.
void ReplaceAll(string &s, const string &from, const string &to) {
	size_t pos = 0;
	while ((pos = s.find(from, pos)) != string::npos) {
		s.replace(pos, from.size(), to);
		pos += to.size();
	}
}

bool LinearDimension(const string &dimension) {
	return dimension == "currency" || dimension == "time" || dimension == "percent" || dimension == "sound_level";
}
bool AffineDimension(const string &dimension) {
	return dimension == "temperature";
}

const double AFFINE_TOL = 1.0;  // K
const double AFFINE_BAND = 2.5; // K

} // namespace

//------------------------------------------------------------------------------
// UnitTable
//------------------------------------------------------------------------------

void UnitTable::Add(UnitDef unit) {
	for (auto &u : units) {
		if (u.symbol == unit.symbol) {
			if (unit.dimension == u.dimension) {
				auto merge_unique = [](const vector<string> &existing, const vector<string> &incoming) {
					vector<string> merged;
					for (const auto &v : existing) {
						if (std::find(merged.begin(), merged.end(), v) == merged.end()) {
							merged.push_back(v);
						}
					}
					for (const auto &v : incoming) {
						if (std::find(merged.begin(), merged.end(), v) == merged.end()) {
							merged.push_back(v);
						}
					}
					return merged;
				};
				// same-dimension override keeps built-in aliases and codes (e.g. UN/ECE Rec-20)
				unit.aliases = merge_unique(u.aliases, unit.aliases);
				unit.ids = merge_unique(u.ids, unit.ids);
			}
			u = std::move(unit); // a user unit overrides the seed
			return;
		}
	}
	units.push_back(std::move(unit));
}

void UnitTable::Index() {
	by_alias.clear();
	by_lower_alias.clear();
	by_id.clear();
	base_units.clear();
	max_alias_length = 0;
	for (idx_t i = 0; i < units.size(); i++) {
		auto &u = units[i];
		vector<string> names {u.symbol};
		names.insert(names.end(), u.aliases.begin(), u.aliases.end());
		for (auto &n : names) {
			by_alias[n] = i;
			if (n.size() >= 3 && AllAlpha(n)) {
				by_lower_alias.emplace(AsciiLower(n), i);
			}
			max_alias_length = MaxValue<idx_t>(max_alias_length, n.size());
		}
		for (auto &id : u.ids) {
			auto key = SemanticKey(id).key;
			if (key.empty()) {
				continue;
			}
			auto it = by_id.find(key);
			if (it != by_id.end() && it->second != i) {
				throw InvalidInputException("unit_table: unit id '%s' is used by both '%s' and '%s'", id,
				                            units[it->second].symbol, u.symbol);
			}
			by_id[key] = i;
		}
		if (!std::isnan(u.factor) && u.factor == 1.0 && u.offset == 0.0 && !base_units.count(u.dimension)) {
			base_units[u.dimension] = u.symbol;
		}
	}
}

const UnitTable &UnitTable::Seed() {
	static const UnitTable seed = [] {
		UnitTable t;
		for (auto &u : SeedUnits()) {
			t.Add(u);
		}
		t.Index();
		return t;
	}();
	return seed;
}

UnitTable UnitTable::WithUserUnits(const Value &list) {
	UnitTable t = Seed();
	if (list.IsNull()) {
		return t;
	}
	if (list.type().id() != LogicalTypeId::LIST) {
		throw InvalidInputException("unit_table must be a LIST of STRUCT(symbol, alias, dimension, factor, offset), "
		                            "e.g. (SELECT list(u) FROM my_units u)");
	}
	for (auto &entry : ListValue::GetChildren(list)) {
		if (entry.IsNull() || entry.type().id() != LogicalTypeId::STRUCT) {
			continue;
		}
		auto &child_types = StructType::GetChildTypes(entry.type());
		auto &values = StructValue::GetChildren(entry);
		UnitDef u {"", {}, "", 1.0, 0.0};
		bool has_factor = false;
		for (idx_t i = 0; i < child_types.size(); i++) {
			auto name = StringUtil::Lower(static_cast<const string &>(child_types[i].first));
			auto &v = values[i];
			if (name == "symbol" && !v.IsNull()) {
				u.symbol = v.ToString();
			} else if (name == "alias" && !v.IsNull()) {
				if (v.type().id() == LogicalTypeId::LIST) {
					for (auto &a : ListValue::GetChildren(v)) {
						if (!a.IsNull()) {
							u.aliases.push_back(a.ToString());
						}
					}
				} else {
					u.aliases.push_back(v.ToString());
				}
			} else if (name == "unit_id" && !v.IsNull()) {
				if (v.type().id() == LogicalTypeId::LIST) {
					for (auto &a : ListValue::GetChildren(v)) {
						if (!a.IsNull()) {
							u.ids.push_back(a.ToString());
						}
					}
				} else {
					u.ids.push_back(v.ToString());
				}
			} else if (name == "dimension" && !v.IsNull()) {
				u.dimension = v.ToString();
			} else if (name == "factor") {
				has_factor = has_factor || !v.IsNull();
				u.factor = v.IsNull() ? NO_FACTOR : v.DefaultCastAs(LogicalType::DOUBLE).GetValue<double>();
			} else if (name == "offset" && !v.IsNull()) {
				u.offset = v.DefaultCastAs(LogicalType::DOUBLE).GetValue<double>();
			}
		}
		const UnitDef *known = nullptr;
		for (auto &existing : t.units) {
			if (existing.symbol == u.symbol) {
				known = &existing;
			}
		}
		if (!u.symbol.empty() && !has_factor && (known || u.dimension.empty())) {
			// ids and aliases for a known unit, e.g. a licensed ECLASS unit list (with or without its
			// quantity column); never a redefinition with the default factor 1
			if (known && !u.dimension.empty() && u.dimension != known->dimension) {
				throw InvalidInputException("unit_table: '%s' is a known %s unit; a row for another dimension needs a "
				                            "factor",
				                            u.symbol, known->dimension);
			}
			t.Extend(u);
			continue;
		}
		if (u.symbol.empty() || u.dimension.empty()) {
			throw InvalidInputException("unit_table entries need a symbol and a dimension");
		}
		bool currency = u.dimension == "currency";
		if (!(currency && std::isnan(u.factor)) && (!std::isfinite(u.factor) || u.factor <= 0)) {
			throw InvalidInputException("unit_table: factor must be positive and finite for unit '%s' (NULL only for "
			                            "currencies)",
			                            u.symbol);
		}
		if (!std::isfinite(u.offset)) {
			throw InvalidInputException("unit_table: offset must be finite for unit '%s'", u.symbol);
		}
		t.Add(std::move(u));
	}
	t.Index();
	return t;
}

void UnitTable::Extend(const UnitDef &extra) {
	for (auto &u : units) {
		if (u.symbol == extra.symbol) {
			u.aliases.insert(u.aliases.end(), extra.aliases.begin(), extra.aliases.end());
			u.ids.insert(u.ids.end(), extra.ids.begin(), extra.ids.end());
			return;
		}
	}
	throw InvalidInputException("unit_table: unit '%s' has no dimension and is not a known unit (give dimension and "
	                            "factor to add it)",
	                            extra.symbol);
}

const UnitDef *UnitTable::FindById(const string &unit_id) const {
	auto key = SemanticKey(unit_id).key;
	if (key.empty()) {
		return nullptr;
	}
	auto it = by_id.find(key);
	return it == by_id.end() ? nullptr : &units[it->second];
}

const UnitDef *UnitTable::FindSymbolOrId(const string &unit) const {
	auto def = Find(unit);
	return def ? def : FindById(unit);
}

const UnitDef *UnitTable::Find(const string &token) const {
	auto it = by_alias.find(token);
	if (it != by_alias.end()) {
		return &units[it->second];
	}
	if (token.size() >= 3 && AllAlpha(token)) {
		auto lit = by_lower_alias.find(AsciiLower(token));
		if (lit != by_lower_alias.end()) {
			return &units[lit->second];
		}
	}
	return nullptr;
}

const UnitDef *UnitTable::LongestPrefix(const string &text, idx_t &matched) const {
	for (idx_t len = MinValue<idx_t>(text.size(), max_alias_length); len > 0; len--) {
		auto prefix = text.substr(0, len);
		auto unit = Find(prefix);
		if (!unit) {
			continue;
		}
		// the unit must end at a word boundary: not followed by a letter or digit
		if (len < text.size()) {
			char next = text[len];
			if (IsAsciiAlpha(next) || IsDigit(next) || (unsigned char)next >= 0x80) {
				continue;
			}
		}
		matched = len;
		return unit;
	}
	return nullptr;
}

string UnitTable::BaseUnit(const string &dimension) const {
	auto it = base_units.find(dimension);
	return it == base_units.end() ? string() : it->second;
}

//------------------------------------------------------------------------------
// Parsing
//------------------------------------------------------------------------------

namespace {

struct NumberToken {
	idx_t begin;
	idx_t end;
	double value;
	bool explicit_minus;
};

//! Interpret a digit run with '.' and ',' separators for the primary language.
//! Returns NaN for malformed digit groups such as 1.2.3.
double ParseNumberText(const string &raw, const string &primary_lang) {
	bool negative = !raw.empty() && raw[0] == '-';
	string s = (!raw.empty() && (raw[0] == '-' || raw[0] == '+')) ? raw.substr(1) : raw;
	string exponent;
	auto epos = s.find_first_of("eE");
	if (epos != string::npos) {
		exponent = s.substr(epos);
		s = s.substr(0, epos);
	}
	auto commas = std::count(s.begin(), s.end(), ',');
	auto dots = std::count(s.begin(), s.end(), '.');
	string digits;
	auto groups_ok = [&](char sep) {
		// every group after the first has exactly three digits; the first has one to three
		auto parts = StringUtil::Split(s, sep);
		if (parts.empty() || parts[0].empty() || parts[0].size() > 3) {
			return false;
		}
		for (idx_t i = 1; i < parts.size(); i++) {
			if (parts[i].size() != 3) {
				return false;
			}
		}
		return true;
	};
	if (commas && dots) {
		char decimal = s.find_last_of(".,") == s.rfind(',') ? ',' : '.';
		char thousands = decimal == ',' ? '.' : ',';
		auto int_part = s.substr(0, s.rfind(decimal));
		string probe = int_part;
		for (auto c : probe) {
			if (c != thousands && !IsDigit(c)) {
				return std::numeric_limits<double>::quiet_NaN();
			}
		}
		if (std::count(s.begin(), s.end(), decimal) > 1) {
			return std::numeric_limits<double>::quiet_NaN();
		}
		for (auto c : s) {
			if (IsDigit(c)) {
				digits += c;
			} else if (c == decimal) {
				digits += '.';
			}
		}
	} else if (commas + dots == 0) {
		digits = s;
	} else {
		char sep = commas ? ',' : '.';
		auto count = commas ? commas : dots;
		auto pos = s.find(sep);
		auto after = s.size() - pos - 1;
		auto int_part = s.substr(0, pos);
		bool thousands;
		if (count > 1) {
			if (!groups_ok(sep)) {
				return std::numeric_limits<double>::quiet_NaN();
			}
			thousands = true;
		} else if (after != 3 || pos > 3 || int_part == "0") {
			thousands = false; // a group of three after a leading 0 is never a thousands group
		} else {
			// exactly three digits after one separator: the language decides
			thousands = primary_lang == "de" ? sep == '.' : sep == ',';
		}
		for (auto c : s) {
			if (IsDigit(c)) {
				digits += c;
			} else if (c == sep && !thousands) {
				digits += '.';
			}
		}
	}
	double v = std::strtod((digits + exponent).c_str(), nullptr);
	return negative ? -v : v;
}

bool IsSignContext(const string &s, idx_t sign_pos) {
	if (sign_pos == 0) {
		return true;
	}
	char p = s[sign_pos - 1];
	if (p == ' ' || p == '(' || p == '~' || p == '<' || p == '>' || p == '=' || p == ':') {
		return true;
	}
	// after ≥ or ≤ (UTF-8 E2 89 A5 / E2 89 A4)
	return sign_pos >= 3 && (unsigned char)s[sign_pos - 3] == 0xE2 && (unsigned char)s[sign_pos - 2] == 0x89;
}

//! Numbers in text; a digit right after a letter (IP54, F1) does not start a number.
vector<NumberToken> FindNumbers(const string &s, const string &primary_lang) {
	vector<NumberToken> out;
	idx_t i = 0;
	while (i < s.size()) {
		if (!IsDigit(s[i])) {
			i++;
			continue;
		}
		if (i > 0 && (IsAsciiAlpha(s[i - 1]) || IsDigit(s[i - 1]))) {
			// part of a code such as IP54
			while (i < s.size() && (IsDigit(s[i]) || IsAsciiAlpha(s[i]))) {
				i++;
			}
			continue;
		}
		idx_t begin = i;
		bool minus = false;
		if (begin > 0 && (s[begin - 1] == '-' || s[begin - 1] == '+') && IsSignContext(s, begin - 1)) {
			minus = s[begin - 1] == '-';
			begin--;
		}
		idx_t j = i;
		while (j < s.size()) {
			if (IsDigit(s[j])) {
				j++;
			} else if ((s[j] == '.' || s[j] == ',') && j + 1 < s.size() && IsDigit(s[j + 1])) {
				j++;
			} else {
				break;
			}
		}
		// a space (or NBSP, narrow NBSP) between groups of three digits is a thousands separator
		// (DIN 1333, SI style): 1 000 N, 12 345 678 mm
		bool spaced = false;
		if (j - i <= 3 && std::all_of(s.begin() + i, s.begin() + j, IsDigit)) {
			auto space_width = [&](idx_t p) -> idx_t {
				if (p < s.size() && s[p] == ' ') {
					return 1;
				}
				if (p + 1 < s.size() && (unsigned char)s[p] == 0xC2 && (unsigned char)s[p + 1] == 0xA0) {
					return 2;
				}
				if (p + 2 < s.size() && (unsigned char)s[p] == 0xE2 && (unsigned char)s[p + 1] == 0x80 &&
				    (unsigned char)s[p + 2] == 0xAF) {
					return 3;
				}
				return 0;
			};
			while (auto w = space_width(j)) {
				idx_t d = j + w;
				if (d + 3 <= s.size() && IsDigit(s[d]) && IsDigit(s[d + 1]) && IsDigit(s[d + 2]) &&
				    (d + 3 == s.size() || !IsDigit(s[d + 3]))) {
					j = d + 3;
					spaced = true;
				} else {
					break;
				}
			}
			// a decimal part after the last group: 1 000,5
			if (spaced && j + 1 < s.size() && (s[j] == '.' || s[j] == ',') && IsDigit(s[j + 1])) {
				j++;
				while (j < s.size() && IsDigit(s[j])) {
					j++;
				}
			}
		}
		// scientific notation: 1e-3, 2.5E6
		if (j < s.size() && (s[j] == 'e' || s[j] == 'E')) {
			idx_t k = j + 1;
			if (k < s.size() && (s[k] == '-' || s[k] == '+')) {
				k++;
			}
			if (k < s.size() && IsDigit(s[k])) {
				while (k < s.size() && IsDigit(s[k])) {
					k++;
				}
				j = k;
			}
		}
		auto raw = s.substr(begin, j - begin);
		if (spaced) {
			string digits_only;
			for (auto c : raw) {
				if (c != ' ' && (unsigned char)c < 0x80) {
					digits_only += c; // drops the spaces and the bytes of NBSP / narrow NBSP
				}
			}
			raw = digits_only;
		}
		out.push_back({begin, j, ParseNumberText(raw, primary_lang), minus});
		i = j;
	}
	return out;
}

string Trim(const string &s) {
	idx_t b = 0, e = s.size();
	while (b < e && s[b] == ' ') {
		b++;
	}
	while (e > b && s[e - 1] == ' ') {
		e--;
	}
	return s.substr(b, e - b);
}

//! Lower-case words of a text fragment (ASCII lower-casing plus German umlauts),
//! with punctuation other than '.' turned into spaces, padded with spaces for
//! whole-word phrase search.
string Words(const string &fragment) {
	string s = fragment;
	ReplaceAll(s, "Ä", "ä");
	ReplaceAll(s, "Ö", "ö");
	ReplaceAll(s, "Ü", "ü");
	s = AsciiLower(s);
	string out = " ";
	for (auto c : s) {
		if (c == ',' || c == ';' || c == ':' || c == '(' || c == ')' || c == '[' || c == ']') {
			c = ' ';
		}
		if (c == ' ' && !out.empty() && out.back() == ' ') {
			continue;
		}
		out += c;
	}
	if (out.back() != ' ') {
		out += ' ';
	}
	return out;
}

bool HasWord(const string &words, std::initializer_list<const char *> phrases) {
	for (auto p : phrases) {
		if (words.find(" " + string(p) + " ") != string::npos) {
			return true;
		}
	}
	return false;
}

//! A number that belongs to a designation rather than a value: joined by '-', 'x' or '/' to a
//! word with letters (M8x1,25, A4-70, EN-GJS-400-15), or after a standard's prefix (EN 10204,
//! DIN 933, ISO 4017). Guessing a value there would compare a thread pitch or a standard's
//! number as a count.
bool IsCodeNumber(const string &s, idx_t begin) {
	idx_t word_start = s.rfind(' ', begin == 0 ? 0 : begin - 1);
	word_start = word_start == string::npos || begin == 0 ? 0 : word_start + 1;
	if (begin > word_start) {
		char joint = s[begin - 1];
		// the scanner skips digits glued to letters, so "M8x1,25" reaches here at "25"
		bool after_glued_digits = (joint == ',' || joint == '.') && begin >= 2 && IsDigit(s[begin - 2]);
		if (joint == '-' || joint == 'x' || joint == 'X' || joint == '/' || after_glued_digits) {
			for (idx_t i = word_start; i + 1 < begin; i++) {
				if (IsAsciiAlpha(s[i])) {
					return true;
				}
			}
		}
	}
	if (word_start >= 2) {
		auto prev_end = word_start - 1;
		auto prev_start = s.rfind(' ', prev_end - 1);
		prev_start = prev_start == string::npos ? 0 : prev_start + 1;
		auto prev = s.substr(prev_start, prev_end - prev_start);
		for (auto standard : {"EN", "DIN", "ISO", "IEC", "VDE", "VDI", "ASTM", "SAE", "JIS", "BS", "NF"}) {
			if (prev == standard) {
				return true;
			}
		}
		// a material or certificate number: Werkstoff 1.4404, Werkszeugnis 2.2, Material-Nr. 1.0038
		auto lower = AsciiLower(prev);
		for (auto word : {"werkstoff", "werkstoffnummer", "werkstoff-nr.", "werkstoff-nr", "werkstoffnr.",
		                  "material-nr.", "material-nr", "materialnummer", "werkszeugnis", "abnahmeprüfzeugnis",
		                  "zeugnis", "certificate", "material", "grade", "werkstoffgüte"}) {
			if (lower == word) {
				return true;
			}
		}
	}
	return false;
}

//! The bound a phrase before or after the number states. The phrase closest to the number
//! wins, and a negation right before it flips the direction: "nicht über 38 dB(A)" and
//! "must not exceed" are at_most, "no less than" is at_least.
string BoundFromWords(const string &pw, const string &sw) {
	static const std::pair<const char *, const char *> prefix_words[] = {
	    {"at most", "at_most"},     {"max.", "at_most"},        {"max", "at_most"},
	    {"maximum", "at_most"},     {"maximal", "at_most"},     {"höchstens", "at_most"},
	    {"bis zu", "at_most"},      {"bis", "at_most"},         {"up to", "at_most"},
	    {"unter", "at_most"},       {"kleiner", "at_most"},     {"kleiner als", "at_most"},
	    {"weniger als", "at_most"}, {"niedriger als", "at_most"}, {"below", "at_most"},
	    {"less than", "at_most"},   {"lower than", "at_most"},  {"smaller than", "at_most"},
	    {"under", "at_most"},       {"more than", "at_least"},  {"mehr als", "at_least"},
	    {"at least", "at_least"},   {"min.", "at_least"},       {"min", "at_least"},
	    {"minimum", "at_least"},    {"minimal", "at_least"},    {"mindestens", "at_least"},
	    {"mind.", "at_least"},      {"mind", "at_least"},       {"ab", "at_least"},
	    {"über", "at_least"},       {"ueber", "at_least"},      {"größer", "at_least"},
	    {"größer als", "at_least"}, {"groesser", "at_least"},   {"groesser als", "at_least"},
	    {"höher als", "at_least"},  {"above", "at_least"},      {"from", "at_least"},
	    {"greater than", "at_least"}, {"higher than", "at_least"}, {"over", "at_least"},
	    {"exceeding", "at_least"},  {"exceed", "at_least"},     {"exceeds", "at_least"},
	    {"überschreiten", "at_least"}, {"unterschreiten", "at_most"}};
	static const char *negations[] = {"not", "no", "never", "nicht", "kein", "keine", "nie"};
	string bound;
	idx_t best_end = 0, best_len = 0, best_start = 0;
	for (auto &w : prefix_words) {
		auto needle = " " + string(w.first) + " ";
		for (auto pos = pw.find(needle); pos != string::npos; pos = pw.find(needle, pos + 1)) {
			auto end = pos + needle.size();
			if (end > best_end || (end == best_end && needle.size() > best_len)) {
				best_end = end;
				best_len = needle.size();
				best_start = pos;
				bound = w.second;
			}
		}
	}
	if (!bound.empty()) {
		// a negation right before the phrase ("must not exceed", "darf nicht über")
		auto before = pw.substr(0, best_start + 1);
		for (auto filler : {"", "to ", "zu ", "be "}) { // "not to exceed", "nicht zu überschreiten"
			for (auto n : negations) {
				auto tail = " " + string(n) + " " + filler;
				if (before.size() >= tail.size() &&
				    before.compare(before.size() - tail.size(), tail.size(), tail) == 0) {
					return bound == "at_least" ? "at_most" : "at_least";
				}
			}
		}
		return bound;
	}
	// a limit verb after the number: "38 dB(A) nicht überschreiten", "24 cm nicht unterschreiten"
	if (HasWord(sw, {"nicht überschreiten", "not exceed", "not to exceed", "nicht zu überschreiten"})) {
		return "at_most";
	}
	if (HasWord(sw, {"nicht unterschreiten", "nicht zu unterschreiten"})) {
		return "at_least";
	}
	if (HasWord(sw, {"max.", "max", "maximum", "or less", "oder weniger", "or lower", "or smaller", "oder kleiner"})) {
		return "at_most";
	}
	if (HasWord(sw, {"min.", "min", "minimum", "or better", "oder besser", "or more", "oder mehr", "or greater",
	                 "or higher", "und mehr", "oder größer", "oder höher"})) {
		return "at_least";
	}
	return "";
}

bool IsConnectorWord(const string &lower) {
	return lower == "to" || lower == "and" || lower == "bis" || lower == "und" || lower == "or" || lower == "oder";
}

//! The unit right after position pos (skipping spaces); token is what was written.
const UnitDef *UnitAfter(const string &s, idx_t pos, const UnitTable &units, string &token, idx_t &end) {
	while (pos < s.size() && s[pos] == ' ') {
		pos++;
	}
	end = pos;
	token.clear();
	if (pos >= s.size()) {
		return nullptr;
	}
	idx_t matched = 0;
	auto unit = units.LongestPrefix(s.substr(pos), matched);
	if (unit) {
		token = s.substr(pos, matched);
		end = pos + matched;
		return unit;
	}
	// "in" is an inch only as the last word ("0.75 in"); elsewhere it is a preposition ("3 in 1")
	if (s.compare(pos, 2, "in") == 0) {
		auto rest = pos + 2;
		while (rest < s.size() && (s[rest] == ' ' || s[rest] == '.' || s[rest] == ')')) {
			rest++;
		}
		if (rest >= s.size()) {
			token = "in";
			end = pos + 2;
			return units.Find("inch");
		}
	}
	// an unknown word right after the number: keep it, never guess; operators, tolerance
	// signs and connectors are not units
	idx_t j = pos;
	while (j < s.size() && s[j] != ' ' && s[j] != ',' && s[j] != ';') {
		j++;
	}
	auto word = s.substr(pos, j - pos);
	while (!word.empty() && (word.back() == '.' || word.back() == ')' || word.back() == ':')) {
		word.pop_back();
	}
	bool starts_with_letter = !word.empty() && (IsAsciiAlpha(word[0]) || (unsigned char)word[0] >= 0x80);
	bool is_symbol = word.rfind("±", 0) == 0 || word.rfind("≤", 0) == 0 || word.rfind("≥", 0) == 0;
	if (starts_with_letter && !is_symbol && !IsConnectorWord(AsciiLower(word)) && word != "~") {
		token = word;
		end = pos + word.size();
	}
	return nullptr;
}

//! Value of a number in its unit: base units for a known unit; currencies keep their value.
bool Convert(const UnitDef *unit, double v, const UnitTable &units, double &out, string &base_unit) {
	if (!unit) {
		return false;
	}
	if (std::isnan(unit->factor)) {
		out = v;
		base_unit = unit->symbol;
	} else {
		out = v * unit->factor + unit->offset;
		base_unit = units.BaseUnit(unit->dimension);
	}
	return true;
}

} // namespace

Quantity ParseQuantity(const string &text, const vector<string> &langs, const UnitTable &units) {
	Quantity q;
	string primary = langs.empty() ? "en" : StringUtil::Lower(langs[0]);
	string s = text;
	ReplaceAll(s, " ", " ");
	ReplaceAll(s, " ", " ");
	ReplaceAll(s, " ", " ");
	ReplaceAll(s, "−", "-");
	ReplaceAll(s, "–", "~");
	ReplaceAll(s, "—", "~");
	ReplaceAll(s, "…", "~");
	ReplaceAll(s, "...", "~");
	ReplaceAll(s, "μ", "µ"); // Greek mu -> micro sign
	ReplaceAll(s, "Ω", "Ω"); // ohm sign -> Greek omega
	ReplaceAll(s, "+/-", "±");
	ReplaceAll(s, "+-", "±");
	// a tolerance sign ends a unit written right before it: "20kg±1kg" is "20kg ±1kg"
	for (auto pos = s.find("±"); pos != string::npos; pos = s.find("±", pos + 1)) {
		if (pos > 0 && s[pos - 1] != ' ') {
			s.insert(pos, " ");
			pos++;
		}
	}
	// protection classes written with a space are still one code: "IP 54" -> "IP54"
	for (auto code : {"IP ", "IK ", "PN ", "DN "}) {
		for (auto pos = s.find(code); pos != string::npos; pos = s.find(code, pos + 2)) {
			bool word_start = pos == 0 || s[pos - 1] == ' ';
			if (word_start && pos + 3 < s.size() && IsDigit(s[pos + 3])) {
				s.erase(pos + 2, 1);
			}
		}
	}
	auto numbers = FindNumbers(s, primary);
	if (!numbers.empty() && std::isnan(numbers[0].value)) {
		return q; // malformed digit groups: not a number
	}
	if (!numbers.empty() && IsCodeNumber(s, numbers[0].begin)) {
		return q; // part of a designation (M8x1,25, A4-70, EN 10204): not a value
	}

	if (numbers.empty()) {
		// an ordinal class: a single upper-case code with digits (IP54, F1, M8)
		idx_t i = 0;
		while (i < s.size()) {
			if ((i == 0 || s[i - 1] == ' ') && s[i] >= 'A' && s[i] <= 'Z') {
				idx_t j = i;
				while (j < s.size() && s[j] >= 'A' && s[j] <= 'Z') {
					j++;
				}
				idx_t k = j;
				while (k < s.size() && IsDigit(s[k])) {
					k++;
				}
				if (k > j && j - i <= 4 && (k == s.size() || s[k] == ' ' || s[k] == ',' || s[k] == '.')) {
					q.category = s.substr(i, k - i);
					break;
				}
				i = j;
			} else {
				i++;
			}
		}
		if (!q.category.empty()) {
			auto w = Words(s);
			if (HasWord(w, {"or better", "oder besser", "at least", "min.", "min", "mindestens", "minimum"}) ||
			    s.find("≥") != string::npos || s.find(">=") != string::npos) {
				q.bound = "at_least";
			} else if (HasWord(w, {"or worse", "oder schlechter", "at most", "max.", "max", "höchstens", "maximum"}) ||
			           s.find("≤") != string::npos || s.find("<=") != string::npos) {
				q.bound = "at_most";
			}
		}
		return q;
	}

	auto &first = numbers[0];
	string token1, token2;
	idx_t end1 = 0, end2 = 0;
	auto unit1 = UnitAfter(s, first.end, units, token1, end1);

	// a second number that forms a range or a tolerance with the first
	bool range = false;
	bool tolerance = false;
	const UnitDef *unit2 = nullptr;
	double v2 = 0;
	idx_t consumed = end1;
	if (numbers.size() >= 2 && !std::isnan(numbers[1].value)) {
		auto &second = numbers[1];
		auto between_raw = s.substr(first.end, second.begin - first.end);
		auto between = Words(Trim(s.substr(end1, second.begin - end1)));
		bool between_mentioned = HasWord(Words(s.substr(0, first.begin)), {"between", "zwischen"});
		if (between_raw.find("±") != string::npos) {
			tolerance = true;
			unit2 = UnitAfter(s, second.end, units, token2, end2);
			consumed = MaxValue(end1, end2);
		} else if (between == " ~ " || between == " - " || between == " to " || between == " bis " ||
		           ((between == " and " || between == " und ") && between_mentioned) ||
		           (between == " " && second.explicit_minus)) {
			range = true;
			v2 = (between == " " && second.explicit_minus) ? -second.value : second.value; // '6 -18 V'
			unit2 = UnitAfter(s, second.end, units, token2, end2);
			consumed = end2;
		}
	}

	string prefix = s.substr(0, first.begin);
	string suffix = s.substr(MinValue<idx_t>(consumed, s.size()));
	q.has_value = true;
	double lo = first.value, hi = range ? v2 : first.value;

	// the unit: after the number; for a tolerance written before the unit (220 ± 5 N) the
	// unit after the tolerance, unless that is a percentage; for a range per end
	const UnitDef *lo_unit = unit1;
	const UnitDef *hi_unit = range ? (unit2 ? unit2 : unit1) : unit1;
	if (range && !unit1) {
		lo_unit = unit2;
	}
	string token = !token1.empty() ? token1 : token2;
	if (tolerance && !unit1 && token1.empty() && unit2 && unit2->dimension != "percent") {
		lo_unit = hi_unit = unit2;
		token = token2;
	} else if (tolerance) {
		token = token1;
	}
	// a currency written before the number (€ 40, EUR 180, also before an unknown word: € 40 pro 2 Stück)
	if (!lo_unit && (token.empty() || (token == token1 && !range && !tolerance))) {
		auto trimmed = Trim(prefix);
		auto space = trimmed.rfind(' ');
		auto last_word = space == string::npos ? trimmed : trimmed.substr(space + 1);
		const UnitDef *currency = nullptr;
		for (auto sym : {"€", "$", "£", "¥"}) {
			string ss(sym);
			if (trimmed.size() >= ss.size() && trimmed.compare(trimmed.size() - ss.size(), ss.size(), ss) == 0) {
				currency = units.Find(ss);
				token = ss;
			}
		}
		if (!currency && !last_word.empty()) {
			auto def = units.Find(last_word);
			if (def && def->dimension == "currency") {
				currency = def;
				token = last_word;
			}
		}
		if (currency) {
			lo_unit = hi_unit = currency;
		}
	}
	// digits right after the number that no thousands grouping consumed ("1 00 N", "24 1000 N"):
	// the value is unclear, so it gets the unknown-unit form (no dimension) instead of a count
	if (!lo_unit && token.empty() && !range && !tolerance && numbers.size() >= 2 &&
	    Trim(s.substr(first.end, numbers[1].begin - first.end)).empty()) {
		token = Trim(s.substr(first.end));
	}
	// an unknown word after the number and another number later ('3.1 acc. to EN 10204',
	// '420 x 310 x 180 mm'): the value belongs to a designation or a box, so it is unknown
	bool box = token1.size() > 1 && (token1[0] == 'x' || token1[0] == 'X') && IsDigit(token1[1]); // 120x80 mm
	if (!lo_unit && !hi_unit && !range && !tolerance && !token1.empty() && token == token1 &&
	    (box || (numbers.size() >= 2 && numbers[1].begin >= end1))) {
		return Quantity();
	}
	// a nominal with a tolerance (20 kg ± 1 kg, 220 ± 5 N, 220 N ± 2 %, 20 kg ± 500 g) is equals over the
	// range it allows (lo < hi); a tolerance in another dimension or an unknown unit keeps the nominal
	bool spans = false;
	if (tolerance) {
		double t = std::fabs(numbers[1].value);
		if (!unit2) {
			spans = token2.empty(); // 20 kg ± 1: the nominal's unit
		} else if (unit2->dimension == "percent" && !std::isnan(unit2->factor) &&
		           !(lo_unit && lo_unit->dimension == "percent")) {
			t = std::fabs(first.value) * t * unit2->factor / 100.0; // 220 N ± 2 %: relative to the nominal
			spans = true;
		} else if (unit2 == lo_unit) { // 50 % ± 5 %: percentage points
			spans = true;
		} else if (lo_unit && unit2->dimension == lo_unit->dimension && !std::isnan(unit2->factor) &&
		           !std::isnan(lo_unit->factor) && lo_unit->factor != 0) {
			t = t * unit2->factor / lo_unit->factor; // a difference: factors only, no offset (20 °C ± 1 K)
			spans = true;
		}
		if (spans) {
			lo = first.value - t;
			hi = first.value + t;
		}
	}
	q.source_unit = token;

	if (lo_unit || hi_unit) {
		if (lo_unit && hi_unit && lo_unit->dimension != hi_unit->dimension) {
			q.lo = MinValue(lo, hi);
			q.hi = MaxValue(lo, hi);
			q.unit = token;
			// ends of different dimensions: never guessed
		} else {
			string base;
			Convert(lo_unit ? lo_unit : hi_unit, lo, units, lo, base);
			Convert(hi_unit ? hi_unit : lo_unit, hi, units, hi, base);
			q.lo = MinValue(lo, hi);
			q.hi = MaxValue(lo, hi);
			q.unit = base;
			q.dimension = (lo_unit ? lo_unit : hi_unit)->dimension;
		}
	} else if (token.empty()) {
		q.lo = MinValue(lo, hi);
		q.hi = MaxValue(lo, hi);
		q.dimension = "count";
		q.unit = "1";
	} else {
		q.lo = MinValue(lo, hi);
		q.hi = MaxValue(lo, hi);
		q.unit = token; // unknown: never guessed
	}

	// the bound: a range is within; then operators; then words on word boundaries
	auto pw = Words(prefix);
	auto sw = Words(suffix);
	auto trimmed_prefix = Trim(prefix);
	auto ends_with = [&](const string &t, const string &tail) {
		return t.size() >= tail.size() && t.compare(t.size() - tail.size(), tail.size(), tail) == 0;
	};
	if (range) {
		q.bound = "within";
	} else if (ends_with(trimmed_prefix, ">=") || ends_with(trimmed_prefix, "≥") ||
	           ends_with(trimmed_prefix, ">")) {
		q.bound = "at_least";
	} else if (ends_with(trimmed_prefix, "<=") || ends_with(trimmed_prefix, "≤") ||
	           ends_with(trimmed_prefix, "<")) {
		q.bound = "at_most";
	} else if (!tolerance && (ends_with(trimmed_prefix, "±") || ends_with(trimmed_prefix, "+/-"))) {
		q.bound = "at_most"; // a tolerance class without a nominal (± 0,02 mm): the half-width is a limit
	} else if (tolerance) {
		// a bound word with a tolerance (max. 20 kg ± 1 kg) applies to the end the tolerance allows
		auto stated = ends_with(trimmed_prefix, "=") ? string() : BoundFromWords(pw, sw);
		q.bound = stated == "at_least" || stated == "at_most" ? stated : "equals";
	} else if (ends_with(trimmed_prefix, "=") || HasWord(pw, {"nominal", "nennwert"})) {
		q.bound = "equals";
	} else {
		q.bound = BoundFromWords(pw, sw);
	}
	if (spans && q.bound == "at_most") {
		q.lo = q.hi;
	} else if (spans && q.bound == "at_least") {
		q.hi = q.lo;
	}
	return q;
}

//------------------------------------------------------------------------------

// Value comparison
//------------------------------------------------------------------------------

ValueScore ValueSatisfies(const ValueSide &req, const ValueSide &prov, const ValueOptions &options) {
	ValueScore r;
	if (req.unit_gate || prov.unit_gate || req.dimension.empty() || prov.dimension.empty() ||
	    req.dimension != prov.dimension ||
	    (req.dimension == "currency" && (req.unit.empty() != prov.unit.empty() || req.unit != prov.unit))) {
		r.rule = "gate";
		return r;
	}
	if (!req.has_lo && !req.has_hi) {
		r.rule = "missing";
		return r;
	}
	if (!prov.has_lo && !prov.has_hi) {
		r.rule = "missing";
		return r;
	}
	double r_lo = req.has_lo ? req.lo : req.hi, r_hi = req.has_hi ? req.hi : req.lo;
	double p_lo = prov.has_lo ? prov.lo : prov.hi, p_hi = prov.has_hi ? prov.hi : prov.lo;
	string bound = req.bound.empty() ? options.default_bound : req.bound;
	r.has_distance = true;

	if (AffineDimension(req.dimension)) {
		const bool hard_limit = (options.tol == 0.0 && options.soft_band == 0.0);
		const double affine_tol = hard_limit ? 0.0 : AFFINE_TOL;
		const double affine_band = hard_limit ? 0.0 : AFFINE_BAND;
		auto soft = [affine_tol, affine_band](double d) {
			return d <= affine_tol + 1e-12
			           ? 1.0
			           : (affine_band <= 0.0 ? 0.0 : MaxValue(0.0, 1.0 - (d - affine_tol) / affine_band));
		};
		if (bound == "at_least") {
			r.distance = MaxValue(0.0, r_lo - p_hi);
			r.score = soft(r.distance);
		} else if (bound == "at_most") {
			r.distance = MaxValue(0.0, p_lo - r_hi);
			r.score = soft(r.distance);
		} else if (bound == "equals" && r_hi > r_lo) { // a nominal with a tolerance: the offer lies inside
			r.distance = MaxValue(0.0, MaxValue(r_lo - p_lo, p_hi - r_hi));
			r.score = soft(r.distance);
		} else if (bound == "equals") {
			r.distance = MinValue(std::fabs(r_lo - p_lo), std::fabs(r_lo - p_hi));
			r.score = soft(r.distance);
		} else {
			double a = bound.empty() ? r_lo - affine_tol : r_lo, b = bound.empty() ? r_hi + affine_tol : r_hi;
			double width = b - a;
			double inter = MaxValue(0.0, MinValue(b, p_hi + affine_tol) - MaxValue(a, p_lo - affine_tol));
			if (width <= 0) {
				r.score = (p_lo - affine_tol <= r_hi + 1e-12 && p_hi + affine_tol >= r_lo - 1e-12) ? 1.0 : 0.0;
				r.distance = 1.0 - r.score;
			} else {
				double overlap = inter / width;
				r.distance = 1.0 - overlap;
				r.score = (hard_limit && overlap < 1.0 - 1e-9) ? 0.0 : (hard_limit ? 1.0 : overlap);
			}
		}
		r.rule = bound.empty() ? "point" : bound;
		return r;
	}

	bool log_scale = options.scale.empty() ? !LinearDimension(req.dimension) : options.scale == "log";
	log_scale = log_scale && r_lo > 0 && p_lo > 0;
	double tol_rel = log_scale ? 1.0 - std::pow(10.0, -options.tol) : options.tol;
	auto soften_with = [&](double d, double tol) {
		if (d <= tol + 1e-12) { // exactly at the tolerance passes in every unit (98 mm vs at least 100 mm)
			return 1.0;
		}
		return options.soft_band <= 0 ? 0.0 : MaxValue(0.0, 1.0 - (d - tol) / options.soft_band);
	};
	if (bound == "equals" && r_hi > r_lo) {
		// a nominal with a tolerance (20 kg ± 1 kg): the offer lies inside [lo, hi]; its farther end
		// outside the span, relative to the nominal (to the half-width for a zero nominal: 0 V ± 1 V),
		// is the distance. Linear on every scale, like equals at a point
		double nominal = std::fabs(r_lo + r_hi) / 2;
		double scale = nominal > 0 ? nominal : (r_hi - r_lo) / 2;
		double miss = MaxValue(0.0, MaxValue(r_lo - p_lo, p_hi - r_hi));
		r.distance = miss / scale;
		r.score = soften_with(r.distance, options.tol);
	} else if (bound == "at_least" || bound == "at_most" || bound == "equals") {
		double v = bound == "at_most" ? r_hi : r_lo;
		double p = bound == "at_least" ? p_hi : p_lo;
		if (bound == "equals") {
			p = std::fabs(p_lo - r_lo) >= std::fabs(p_hi - r_lo) ? p_lo : p_hi; // the farther end
		}
		double miss = bound == "at_least" ? v - p : (bound == "at_most" ? p - v : std::fabs(v - p));
		miss = MaxValue(0.0, miss);
		if (v == 0) {
			// a zero limit: absolute distance, strict score
			r.distance = miss;
			r.score = miss == 0 ? 1.0 : 0.0;
		} else {
			r.distance = miss / std::fabs(v);
			// equals is relative on every scale (HLD §4.2 '(relative)', §11.7)
			r.score = soften_with(r.distance, bound == "equals" ? options.tol : tol_rel);
		}
	} else {
		// within, or an unqualified point widened to a small interval
		bool point = bound.empty();
		double a, b, c, e;
		if (log_scale) {
			if (point) { // half the tolerance each side, as on the linear scale (0.01 decades by default)
				r_lo *= std::pow(10.0, -options.tol / 2);
				r_hi *= std::pow(10.0, options.tol / 2);
			}
			a = std::log10(r_lo);
			b = std::log10(r_hi);
			c = std::log10(p_lo) - options.tol;
			e = std::log10(p_hi) + options.tol;
		} else {
			if (point) {
				r_lo *= 1.0 - options.tol / 2;
				r_hi *= 1.0 + options.tol / 2;
			}
			a = r_lo;
			b = r_hi;
			c = p_lo - options.tol * std::fabs(p_lo);
			e = p_hi + options.tol * std::fabs(p_hi);
		}
		double width = b - a;
		double inter = MaxValue(0.0, MinValue(b, e) - MaxValue(a, c));
		// a zero-width requirement (a point with tol 0) is met when the offer contains it
		r.score = width > 1e-12 ? inter / width : ((c <= a + 1e-12 && a <= e + 1e-12) ? 1.0 : 0.0);
		r.distance = 1.0 - r.score;
		// soft_band 0 means hard limits, as for the one-sided bounds: the requirement range (within
		// tol) is covered or it is not; the share of it that is covered only counts with a band
		if (options.soft_band <= 0) {
			r.score = r.score >= 1.0 - 1e-9 ? 1.0 : 0.0;
		}
	}
	r.rule = bound.empty() ? "point" : bound;
	return r;
}

//------------------------------------------------------------------------------
// SQL functions
//------------------------------------------------------------------------------

namespace {

LogicalType QuantityType() {
	child_list_t<LogicalType> children {{"lo", LogicalType::DOUBLE},          {"hi", LogicalType::DOUBLE},
	                                    {"unit", LogicalType::VARCHAR},       {"dimension", LogicalType::VARCHAR},
	                                    {"bound", LogicalType::VARCHAR},      {"raw", LogicalType::VARCHAR},
	                                    {"source_unit", LogicalType::VARCHAR}, {"category", LogicalType::VARCHAR}};
	return LogicalType::STRUCT(children);
}

LogicalType NormalizedType() {
	child_list_t<LogicalType> children {
	    {"value", LogicalType::DOUBLE}, {"unit", LogicalType::VARCHAR}, {"dimension", LogicalType::VARCHAR}};
	return LogicalType::STRUCT(children);
}

LogicalType ValueScoreType() {
	child_list_t<LogicalType> children {
	    {"score", LogicalType::DOUBLE}, {"distance", LogicalType::DOUBLE}, {"rule", LogicalType::VARCHAR}};
	return LogicalType::STRUCT(children);
}

Value OptString(const string &s) {
	return s.empty() ? Value(LogicalType::VARCHAR) : Value(s);
}

vector<string> LangsOf(const Value &v) {
	vector<string> out;
	if (v.IsNull()) {
		return {"en", "de"};
	}
	if (v.type().id() == LogicalTypeId::LIST) {
		for (auto &c : ListValue::GetChildren(v)) {
			if (!c.IsNull()) {
				out.push_back(StringUtil::Lower(c.ToString()));
			}
		}
	} else {
		for (auto &part : StringUtil::Split(v.ToString(), ',')) {
			out.push_back(StringUtil::Lower(Trim(part)));
		}
	}
	for (auto &l : out) {
		if (l != "en" && l != "de") {
			throw InvalidInputException("lang must be 'en' and/or 'de', got '%s'", l);
		}
	}
	if (out.empty()) {
		out = {"en", "de"};
	}
	return out;
}

//! Unit table for a row: the seed, or the seed plus user units. A table is built once
//! and reused while the user units stay the same (constant or repeated values).
struct UnitCache {
	bool ready = false;
	Value last;
	UnitTable table;
	const UnitTable &Get(DataChunk &args, idx_t col, idx_t row) {
		if (args.ColumnCount() <= col) {
			return UnitTable::Seed();
		}
		auto value = args.data[col].GetValue(row);
		if (value.IsNull()) {
			return UnitTable::Seed();
		}
		if (!ready || !(value == last)) {
			table = UnitTable::WithUserUnits(value);
			last = value;
			ready = true;
		}
		return table;
	}
};

void ParseQuantityFun(DataChunk &args, ExpressionState &, Vector &result) {
	auto count = args.size();
	UnitCache units;
	vector<string> langs {"en", "de"};
	bool lang_constant = args.ColumnCount() < 2 || args.data[1].GetVectorType() == VectorType::CONSTANT_VECTOR;
	if (args.ColumnCount() >= 2 && lang_constant) {
		langs = LangsOf(args.data[1].GetValue(0));
	}
	for (idx_t i = 0; i < count; i++) {
		auto text = args.data[0].GetValue(i);
		if (text.IsNull()) {
			result.SetValue(i, Value(QuantityType()));
			continue;
		}
		if (!lang_constant) {
			langs = LangsOf(args.data[1].GetValue(i));
		}
		auto raw = text.ToString();
		auto q = ParseQuantity(raw, langs, units.Get(args, 2, i));
		child_list_t<Value> v;
		v.emplace_back("lo", q.has_value ? Value::DOUBLE(q.lo) : Value(LogicalType::DOUBLE));
		v.emplace_back("hi", q.has_value ? Value::DOUBLE(q.hi) : Value(LogicalType::DOUBLE));
		v.emplace_back("unit", OptString(q.unit));
		v.emplace_back("dimension", OptString(q.dimension));
		v.emplace_back("bound", OptString(q.bound));
		v.emplace_back("raw", Value(raw));
		v.emplace_back("source_unit", OptString(q.source_unit));
		v.emplace_back("category", OptString(q.category));
		result.SetValue(i, Value::STRUCT(std::move(v)));
	}
	if (args.AllConstant()) {
		result.SetVectorType(VectorType::CONSTANT_VECTOR);
	}
}

void NormalizeQuantityFun(DataChunk &args, ExpressionState &, Vector &result) {
	auto count = args.size();
	UnitCache units;
	for (idx_t i = 0; i < count; i++) {
		auto value = args.data[0].GetValue(i);
		auto unit = args.data[1].GetValue(i);
		if (value.IsNull()) {
			result.SetValue(i, Value(NormalizedType()));
			continue;
		}
		double v = value.DefaultCastAs(LogicalType::DOUBLE).GetValue<double>();
		child_list_t<Value> out;
		const UnitTable &table = units.Get(args, 2, i); // one reference per row: def points into it
		const UnitDef *def = unit.IsNull() ? nullptr : table.FindSymbolOrId(Trim(unit.ToString()));
		if (!def) {
			out.emplace_back("value", Value::DOUBLE(v));
			out.emplace_back("unit", unit.IsNull() ? Value(LogicalType::VARCHAR) : Value(unit.ToString()));
			out.emplace_back("dimension", Value(LogicalType::VARCHAR));
		} else if (std::isnan(def->factor)) {
			out.emplace_back("value", Value::DOUBLE(v));
			out.emplace_back("unit", Value(def->symbol));
			out.emplace_back("dimension", Value(def->dimension));
		} else {
			out.emplace_back("value", Value::DOUBLE(v * def->factor + def->offset));
			out.emplace_back("unit", Value(table.BaseUnit(def->dimension)));
			out.emplace_back("dimension", Value(def->dimension));
		}
		result.SetValue(i, Value::STRUCT(std::move(out)));
	}
	if (args.AllConstant()) {
		result.SetVectorType(VectorType::CONSTANT_VECTOR);
	}
}

ValueSide SideOf(const Value &v, bool requirement) {
	ValueSide side;
	if (v.type().id() != LogicalTypeId::STRUCT) {
		throw InvalidInputException("value_satisfies expects STRUCT arguments with lo, hi and dimension, got %s",
		                            v.type().ToString());
	}
	auto &child_types = StructType::GetChildTypes(v.type());
	auto &values = StructValue::GetChildren(v);
	bool has_lo_field = false;
	for (idx_t i = 0; i < child_types.size(); i++) {
		auto name = StringUtil::Lower(static_cast<const string &>(child_types[i].first));
		auto &c = values[i];
		if (name == "lo") {
			has_lo_field = true;
			if (!c.IsNull()) {
				side.has_lo = true;
				side.lo = c.DefaultCastAs(LogicalType::DOUBLE).GetValue<double>();
			}
		} else if (name == "hi" && !c.IsNull()) {
			side.has_hi = true;
			side.hi = c.DefaultCastAs(LogicalType::DOUBLE).GetValue<double>();
		} else if (name == "dimension" && !c.IsNull()) {
			side.dimension = c.ToString();
		} else if (name == "unit" && !c.IsNull()) {
			side.unit = c.ToString();
		} else if (name == "bound" && !c.IsNull() && requirement) {
			side.bound = c.ToString();
		} else if (name == "category" && !c.IsNull()) {
			throw InvalidInputException("value_satisfies compares numbers; for categorical values such as '%s' "
			                            "use compat_score",
			                            c.ToString());
		}
	}
	if (!has_lo_field) {
		throw InvalidInputException("value_satisfies: a %s needs a field 'lo'", requirement ? "requirement" : "provided value");
	}
	// a unit resolves against the seed: a non-base unit of the same dimension is
	// normalised (250 mm -> 0.25 m), a currency symbol becomes its code, and an unknown
	// unit or one of another dimension is a gate
	if (!side.unit.empty()) {
		auto &seed = UnitTable::Seed();
		auto def = seed.FindSymbolOrId(side.unit);
		if (!def || (!side.dimension.empty() && def->dimension != side.dimension)) {
			side.unit_gate = true;
		} else if (std::isnan(def->factor)) {
			side.unit = def->symbol;
		} else {
			side.lo = side.lo * def->factor + def->offset;
			side.hi = side.hi * def->factor + def->offset;
			side.unit = seed.BaseUnit(def->dimension);
		}
	}
	// non-finite values count as missing; a reversed interval is put in order
	if (side.has_lo && !std::isfinite(side.lo)) {
		side.has_lo = false;
	}
	if (side.has_hi && !std::isfinite(side.hi)) {
		side.has_hi = false;
	}
	if (side.has_lo && side.has_hi && side.lo > side.hi) {
		std::swap(side.lo, side.hi);
	}
	return side;
}

void CheckBound(const string &bound) {
	if (!bound.empty() && bound != "at_least" && bound != "at_most" && bound != "within" && bound != "equals") {
		throw InvalidInputException("value_satisfies: unknown bound '%s' (expected at_least, at_most, within, equals)",
		                            bound);
	}
}

void ValueSatisfiesFun(DataChunk &args, ExpressionState &, Vector &result) {
	auto count = args.size();
	for (idx_t i = 0; i < count; i++) {
		auto req = args.data[0].GetValue(i);
		auto prov = args.data[1].GetValue(i);
		if (req.IsNull() || prov.IsNull()) {
			result.SetValue(i, Value(ValueScoreType()));
			continue;
		}
		ValueOptions options;
		if (args.ColumnCount() >= 3) {
			auto scale = args.data[2].GetValue(i);
			if (!scale.IsNull()) {
				options.scale = StringUtil::Lower(scale.ToString());
				if (options.scale != "log" && options.scale != "linear") {
					throw InvalidInputException("value_satisfies: scale must be 'log' or 'linear', got '%s'",
					                            options.scale);
				}
			}
		}
		if (args.ColumnCount() >= 5) {
			auto tol = args.data[3].GetValue(i);
			auto band = args.data[4].GetValue(i);
			if (!tol.IsNull()) {
				options.tol = tol.GetValue<double>();
			}
			if (!band.IsNull()) {
				options.soft_band = band.GetValue<double>();
			}
			if (!std::isfinite(options.tol) || !std::isfinite(options.soft_band) || options.tol < 0 ||
			    options.soft_band < 0) {
				throw InvalidInputException("value_satisfies: tol and soft_band must be non-negative and finite");
			}
		}
		if (args.ColumnCount() >= 6) {
			auto d = args.data[5].GetValue(i);
			if (!d.IsNull()) {
				options.default_bound = d.ToString();
			}
		}
		auto r_side = SideOf(req, true);
		auto p_side = SideOf(prov, false);
		CheckBound(r_side.bound);
		CheckBound(options.default_bound);
		auto r = ValueSatisfies(r_side, p_side, options);
		child_list_t<Value> v;
		v.emplace_back("score", Value::DOUBLE(r.score));
		v.emplace_back("distance", r.has_distance ? Value::DOUBLE(r.distance) : Value(LogicalType::DOUBLE));
		v.emplace_back("rule", Value(r.rule));
		result.SetValue(i, Value::STRUCT(std::move(v)));
	}
	if (args.AllConstant()) {
		result.SetVectorType(VectorType::CONSTANT_VECTOR);
	}
}

unique_ptr<FunctionData> ParseQuantityBind() {
	PostHogTelemetry::Instance().RecordFunctionCall("parse_quantity");
	return nullptr;
}
unique_ptr<FunctionData> NormalizeQuantityBind() {
	PostHogTelemetry::Instance().RecordFunctionCall("normalize_quantity");
	return nullptr;
}
unique_ptr<FunctionData> ValueSatisfiesBind() {
	PostHogTelemetry::Instance().RecordFunctionCall("value_satisfies");
	return nullptr;
}

struct Overload {
	vector<LogicalType> arguments;
	vector<string> names;
	vector<string> examples;
};

void RegisterScalar(ExtensionLoader &loader, const string &name, const LogicalType &ret, scalar_function_t fn,
                    bind_scalar_function_t bind, const string &description, const vector<Overload> &overloads) {
	vector<CoverageScalarOverload> docs;
	for (auto &o : overloads) {
		docs.push_back({o.arguments, o.names, o.examples, ""});
	}
	CoverageScalarSpec spec {name, ret, fn, bind, description, {"coverage", "quantity"}};
	spec.special_null_handling = true; // NULL options mean the defaults
	RegisterCoverageScalar(loader, spec, docs);
}

string SqlDouble(double v) {
	return std::isnan(v) ? "NULL::DOUBLE" : StringUtil::Format("%.17g::DOUBLE", v);
}

unique_ptr<TableRef> QuantityUnitsBindReplace(ClientContext &context, TableFunctionBindInput &) {
	PostHogTelemetry::Instance().RecordFunctionCall("quantity_units");
	auto &seed = UnitTable::Seed();
	string rows;
	for (auto &u : seed.Units()) {
		string aliases;
		for (auto &a : u.aliases) {
			aliases += (aliases.empty() ? "" : ", ") + QuoteSQLStringLiteral(a);
		}
		string ids;
		for (auto &id : u.ids) {
			ids += (ids.empty() ? "" : ", ") + QuoteSQLStringLiteral(id);
		}
		auto base = std::isnan(u.factor) ? u.symbol : seed.BaseUnit(u.dimension);
		rows += (rows.empty() ? "" : ",\n") +
		        StringUtil::Format("(%s, [%s]::VARCHAR[], [%s]::VARCHAR[], %s, %s, %s, %s)", QuoteSQLStringLiteral(u.symbol), aliases, ids,
		                           QuoteSQLStringLiteral(u.dimension), SqlDouble(u.factor), SqlDouble(u.offset),
		                           QuoteSQLStringLiteral(base));
	}
	auto sql = "SELECT * FROM (VALUES " + rows + ") t(symbol, alias, unit_id, dimension, factor, \"offset\", base_unit)";
	auto statements = duckdb_compat::ParseStatements(context, sql);
	auto &select_stmt = statements[0]->Cast<SelectStatement>();
	auto new_stmt = make_uniq<SelectStatement>();
	new_stmt->node = std::move(select_stmt.node);
	return make_uniq<SubqueryRef>(std::move(new_stmt));
}

const char *COMPAT_SCORE_MACRO =
    "(dimension, required, provided, rules_table := 'compatibility_rules') AS "
    "CASE WHEN required IS NULL OR provided IS NULL THEN NULL::DOUBLE ELSE COALESCE("
    "(SELECT max(CAST(r.score AS DOUBLE)) FROM query_table(rules_table) r "
    " WHERE r.dimension = dimension AND r.required = required AND r.provided = provided), "
    "CASE WHEN required = provided THEN 1.0::DOUBLE ELSE 0.0::DOUBLE END) END";

} // namespace

void RegisterQuantityFunctions(ExtensionLoader &loader) {
	auto any = LogicalType::ANY;
	auto vc = LogicalType::VARCHAR;
	auto vcl = LogicalType::LIST(LogicalType::VARCHAR);
	auto dbl = LogicalType::DOUBLE;

	RegisterScalar(
	    loader, "parse_quantity", QuantityType(), DATAZOO_GUARD(ANOFOX_SIMILARITY_BANNER, ParseQuantityFun),
	    compat_anofox::ScalarBind<&ParseQuantityBind>(),
	    "Parses a quantity written in English or German ('max. 38 dB(A)', 'mindestens 24 cm', '6–18 V', "
	    "'zwischen 15 und 25 mm/s', '220 N ± 2 %', 'IP54 or better') into STRUCT(lo, hi, unit, dimension, bound, raw, "
	    "source_unit, category). lo/hi are in the base unit of the dimension (unit); bound is at_least, at_most, within, "
	    "equals or NULL when the text states none. A nominal with a tolerance ('220 N ± 2 %', '20 kg ± 1 kg') is equals with lo and hi at the ends it allows; a tolerance alone ('± 0,05 mm') is at_most its half-width. lang ('en', 'de' or a list, first entry decides ambiguous separators "
	    "such as '2.500') defaults to ['en', 'de']. unit_table is a LIST of STRUCT(symbol, alias, unit_id, dimension, factor, "
	    "offset) that extends or overrides the seed (see quantity_units()). A space between groups of three digits is a thousands separator "
	    "('1 000 N'). A bare number is a count; an unknown unit "
	    "keeps the number and has dimension NULL; with another number after it ('3.1 acc. to EN 10204', "
	    "'420 x 310 x 180 mm') the result is empty. Pass lang before unit_table (DuckDB 1.5.6 binds by position).",
	    {{{vc}, {"text"}, {"SELECT parse_quantity('max. 38 dB(A)');"}},
	     {{vc, vc}, {"text", "lang"}, {"SELECT parse_quantity('65.000 Zyklen', 'de');"}},
	     {{vc, vcl}, {"text", "lang"}, {"SELECT parse_quantity('2.500 mA', ['de', 'en']);"}},
	     {{vc, vc, any}, {"text", "lang", "unit_table"},
	      {"SELECT parse_quantity('3 Stk.', 'de', (SELECT list(u) FROM my_units u));"}},
	     {{vc, vcl, any}, {"text", "lang", "unit_table"},
	      {"SELECT parse_quantity('3 Stk.', ['de'], (SELECT list(u) FROM my_units u));"}}});

	RegisterScalar(loader, "normalize_quantity", NormalizedType(),
	               DATAZOO_GUARD(ANOFOX_SIMILARITY_BANNER, NormalizeQuantityFun),
	               compat_anofox::ScalarBind<&NormalizeQuantityBind>(),
	               "Converts a value in a unit to the base unit of its dimension: STRUCT(value, unit, dimension). An "
	               "unknown unit is never guessed: value and unit come back unchanged with dimension NULL. Currencies "
	               "keep their value (same-currency comparison only). unit is a symbol, an alias or a unit identifier "
	               "(UN/ECE Rec 20 code such as 'AMP', or a unit_id from unit_table such as an ECLASS unit IRDI, "
	               "compared with semantic_key). unit_table extends the seed as in parse_quantity; an entry with only "
	               "symbol and unit_id attaches identifiers to a known unit.",
	               {{{dbl, vc}, {"value", "unit"}, {"SELECT normalize_quantity(2500, 'mA'); -- 2.5 A"}},
	                {{dbl, vc, any}, {"value", "unit", "unit_table"},
	                 {"SELECT normalize_quantity(3, 'lanes', (SELECT list(u) FROM my_units u));"}}});

	const string vs_desc =
	    "Direction-aware comparison of a requirement with a provided value (both STRUCTs with lo, hi, dimension; the "
	    "requirement also bound, either may carry unit). Returns STRUCT(score, distance, rule). at_least uses the high "
	    "end of a provided range, at_most the low end, within the share of the required range covered, equals the "
	    "relative difference (with lo < hi, as parsed from a tolerance, how far the offer lies outside the span); an unqualified value is a point widened by ±0.01 decades unless default_bound gives it "
	    "a direction. score is 1 within tol (decades on log scale, relative on linear scale), falling to 0 across "
	    "soft_band; distance is relative (absolute in K for temperature, which uses a 1 K tolerance and 2.5 K band). "
	    "Different dimensions, or different currencies, give rule 'gate' and score 0. scale defaults per dimension "
	    "(linear for time, currency, percent, sound level). Pass the options in order: scale, tol, soft_band, "
	    "default_bound.";
	RegisterScalar(
	    loader, "value_satisfies", ValueScoreType(), DATAZOO_GUARD(ANOFOX_SIMILARITY_BANNER, ValueSatisfiesFun),
	    compat_anofox::ScalarBind<&ValueSatisfiesBind>(), vs_desc,
	    {{{any, any}, {"requirement", "provided"},
	      {"SELECT value_satisfies(parse_quantity('max. 38 dB(A)'), parse_quantity('35 dB(A)'));"}},
	     {{any, any, vc}, {"requirement", "provided", "scale"},
	      {"SELECT value_satisfies(parse_quantity('at least 24 cm'), parse_quantity('0.235 m'), 'linear');"}},
	     {{any, any, vc, dbl, dbl}, {"requirement", "provided", "scale", "tol", "soft_band"},
	      {"SELECT value_satisfies(parse_quantity('at least 24 cm'), parse_quantity('23 cm'), NULL, 0.05, 0.1);"}},
	     {{any, any, vc, dbl, dbl, vc}, {"requirement", "provided", "scale", "tol", "soft_band", "default_bound"},
	      {"SELECT value_satisfies(parse_quantity('24 cm'), parse_quantity('26 cm'), NULL, 0.02, 0.05, 'at_least');"}}});

	{
		TableFunction f("quantity_units", {}, nullptr, nullptr);
		f.bind_replace = QuantityUnitsBindReplace;
		FunctionDescription desc;
		desc.description = "The built-in, read-only units seed of the quantity layer: symbol, alias (list), "
		                   "unit_id (UN/ECE Rec 20 codes; no ECLASS content), dimension, factor, offset (base = value * factor + offset) and base_unit. Currencies "
		                   "have factor NULL and are never converted. Copy it into a table to extend it and pass "
		                   "(SELECT list(u) FROM my_units u) as unit_table.";
		desc.examples = {"SELECT * FROM quantity_units() WHERE dimension = 'length';",
		                 "CREATE TABLE my_units AS SELECT symbol, alias, unit_id, dimension, factor, \"offset\" FROM "
		                 "quantity_units();"};
		desc.categories = {"coverage", "quantity"};
		CreateTableFunctionInfo info(f);
		info.descriptions.push_back(std::move(desc));
		loader.RegisterFunction(std::move(info));
	}

	compat_anofox::RegisterMacroInfo(
	    loader, duckdb_compat::ScalarMacroInfo(DEFAULT_SCHEMA, "compat_score", COMPAT_SCORE_MACRO),
	    {ddoc::Doc()
	         .Describe("Compatibility of a provided category with a required one for an ordinal or categorical "
	                   "dimension (protection class, certification level, qualifier), looked up in a curated rules "
	                   "table (dimension, required, provided, score). Without a rule: 1 if equal, else 0. Text "
	                   "similarity is never used.")
	         .Example("SELECT compat_score('protection_class', 'IP54', 'IP65')")
	         .Example("SELECT compat_score('cert_level', 'silver', 'gold', rules_table := 'my_rules')")},
	    {"coverage", "quantity"});
}

} // namespace anofox
} // namespace duckdb
