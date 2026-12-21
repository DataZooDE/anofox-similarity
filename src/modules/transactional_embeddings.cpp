#include "modules/transactional_embeddings.hpp"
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
#include "datazoo_function_doc.hpp"
#include "compat_anofox/macro_doc.hpp"

namespace ddoc = datazoo::doc;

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
// Soft Dependency Checking
//------------------------------------------------------------------------------

static const char *CHECK_ANOFOX_FORECAST_AVAILABLE_MACRO = R"(() AS (
			SELECT COUNT(*) > 0
			FROM duckdb_functions()
			WHERE function_name = 'anofox_fcst_ts_features_agg'
		))";

void RegisterCheckAnofoxForecastMacro(ExtensionLoader &loader) {
	compat_anofox::RegisterMacroInfo(loader, duckdb_compat::ScalarMacroInfo(DEFAULT_SCHEMA, "check_anofox_forecast_available", CHECK_ANOFOX_FORECAST_AVAILABLE_MACRO),
	           {ddoc::Doc()
	                .Describe("Returns true when anofox_forecast is loaded with the aggregate anofox_fcst_ts_features_agg, which the transactional embeddings need. anofox_forecast is an optional soft dependency and is never auto-installed.")
	                .Example("SELECT check_anofox_forecast_available()")}, {"similarity", "embeddings"});
}

void EnsureAnofoxForecastLoaded(ClientContext &context, const string &fn_name) {
	// Fail fast, with an actionable message, when the anofox-forecast dependency is missing.
	// Without this guard the inner extract_ts_features() call resolves anofox_fcst_ts_features_agg()
	// at bind time and raises a cryptic Catalog Error, contradicting the documented graceful
	// degradation. We check the catalog directly through a fresh connection.
	Connection dep_con(*context.db);
	auto count = [&](const string &q) -> int64_t {
		auto r = dep_con.Query(q);
		if (!r || r->HasError()) {
			return 0;
		}
		auto chunk = r->Fetch();
		if (!chunk || chunk->size() == 0 || chunk->GetValue(0, 0).IsNull()) {
			return 0;
		}
		return chunk->GetValue(0, 0).GetValue<int64_t>();
	};
	if (count("SELECT COUNT(*) FROM duckdb_functions() WHERE function_name = 'anofox_fcst_ts_features_agg'") == 0) {
		if (count("SELECT COUNT(*) FROM duckdb_extensions() WHERE extension_name = 'anofox_forecast' AND loaded") > 0) {
			throw BinderException(
			    "%s needs the aggregate anofox_fcst_ts_features_agg, which the loaded "
			    "anofox_forecast does not have. Update it: FORCE INSTALL anofox_forecast FROM community; then "
			    "restart and LOAD anofox_forecast;",
			    fn_name);
		}
		throw BinderException("%s needs the anofox_forecast extension, which is not "
		                      "loaded. Install and load it: INSTALL anofox_forecast FROM community; LOAD anofox_forecast;",
		                      fn_name);
	}
}

//------------------------------------------------------------------------------
// compute_transactional_embeddings TableFunction
//------------------------------------------------------------------------------

static unique_ptr<TableRef> ComputeTransactionalEmbeddingsBindReplace(ClientContext &context,
                                                                      TableFunctionBindInput &input) {
	PostHogTelemetry::Instance().RecordFunctionCall("compute_transactional_embeddings");

	// First, so it is the error a read-only database gives: the statistics table is created on load,
	// but not on a read-only database.
	if (!TableExists(context, "transactional_embedding_statistics")) {
		throw InvalidInputException(
		    "compute_transactional_embeddings needs the table transactional_embedding_statistics, which the "
		    "extension creates on load but not on a read-only database. Open the database writable once.");
	}

	// Parameters (all named with defaults):
	// movements_table := 'goods_movements'
	// time_window_days := 365
	// batch_size := NULL
	// batch_offset := 0

	string movements_table = "goods_movements";
	int64_t time_window_days = 365;
	string batch_size = "NULL";
	int64_t batch_offset = 0;

	if (auto value = duckdb_compat::FindNamedParameter(input.named_parameters, "movements_table"); value && !value->IsNull()) {
		movements_table = (*value).GetValue<string>();
	}
	movements_table = ValidateSQLIdentifierPath(movements_table, "movements_table");
	ValidateTableColumns(context, movements_table, {"material_id", "movement_date", "quantity"}, "movements_table");
	ValidateDateColumn(context, movements_table, "movement_date", "movements_table");
	ValidateNumericColumn(context, movements_table, "quantity", "movements_table");

	EnsureAnofoxForecastLoaded(context, "compute_transactional_embeddings");

	// movement_type is optional: use it when the column exists, otherwise substitute NULL so the
	// movement-type ERP features (indices 92-97) degrade to 0 instead of failing to bind.
	bool has_movement_type = false;
	try {
		ValidateTableColumns(context, movements_table, {"movement_type"}, "movements_table");
		has_movement_type = true;
	} catch (...) {
		has_movement_type = false;
	}
	const char *movement_type_expr = has_movement_type ? "movement_type" : "NULL::VARCHAR";
	if (auto value = duckdb_compat::FindNamedParameter(input.named_parameters, "time_window_days"); value && !value->IsNull()) {
		time_window_days = (*value).GetValue<int64_t>();
	}
	if (auto value = duckdb_compat::FindNamedParameter(input.named_parameters, "batch_size"); value && !value->IsNull()) {
		batch_size = std::to_string((*value).GetValue<int64_t>());
	}
	if (auto value = duckdb_compat::FindNamedParameter(input.named_parameters, "batch_offset"); value && !value->IsNull()) {
		batch_offset = (*value).GetValue<int64_t>();
	}

	// Build the complex SQL query
	string sql = StringUtil::Format(R"(
		WITH dependency_check AS (
			SELECT check_anofox_forecast_available() AS is_available
		),
		validated AS (
			SELECT
				CASE
					WHEN NOT is_available THEN
						ERROR('anofox-forecast extension not loaded. ' ||
							  'Please install and load anofox-forecast: ' ||
							  'INSTALL anofox_forecast FROM community; ' ||
							  'LOAD anofox_forecast;')
					ELSE TRUE
				END AS valid
			FROM dependency_check
		),
		filtered_materials AS (
			SELECT DISTINCT material_id
			FROM filter_recent_movements(%s, %lld, 0)
			ORDER BY material_id
			LIMIT CASE WHEN %s IS NOT NULL THEN %s ELSE NULL END
			OFFSET CASE WHEN %s IS NOT NULL THEN %lld ELSE 0 END
		),
		feature_extraction AS (
			SELECT
				material_id,
				NULL::INTEGER AS num_observations,
				features
			FROM extract_ts_features(
				movements_table := %s,
				time_window_days := %lld,
				min_observations := 3,
				batch_size := %s,
				batch_offset := %lld
			)
			WHERE (SELECT valid FROM validated LIMIT 1)
		),
		statistics_lookup AS (
			SELECT
				feature_name,
				COALESCE(mean_value, 0.0) AS mean_value,
				COALESCE(std_value, 1.0) AS std_value
			FROM transactional_embedding_statistics
			WHERE feature_index < 104
		),
		phase2c_features AS (
			SELECT
				gm.material_id,
				COUNT(*) AS total_moves,
				COUNT(*) FILTER (WHERE movement_type = '261')::FLOAT / NULLIF(COUNT(*), 0) AS issue_ratio,  -- 261: goods issue to production
				COUNT(*) FILTER (WHERE movement_type IN ('262', '602'))::FLOAT / NULLIF(COUNT(*), 0) AS reversal_ratio,
				COUNT(*) FILTER (WHERE EXTRACT(DOW FROM movement_date) IN (0, 6))::FLOAT / NULLIF(COUNT(*), 0) AS weekend_ratio,
				CASE
					WHEN COUNT(*) > 0 THEN
						1.0 - (
							CASE WHEN COUNT(*) FILTER (WHERE EXTRACT(DOW FROM movement_date) = 0) > 0 THEN
								-(COUNT(*) FILTER (WHERE EXTRACT(DOW FROM movement_date) = 0)::FLOAT/COUNT(*)) * LN(COUNT(*) FILTER (WHERE EXTRACT(DOW FROM movement_date) = 0)::FLOAT/COUNT(*))
								ELSE 0.0 END +
							CASE WHEN COUNT(*) FILTER (WHERE EXTRACT(DOW FROM movement_date) = 1) > 0 THEN
								-(COUNT(*) FILTER (WHERE EXTRACT(DOW FROM movement_date) = 1)::FLOAT/COUNT(*)) * LN(COUNT(*) FILTER (WHERE EXTRACT(DOW FROM movement_date) = 1)::FLOAT/COUNT(*))
								ELSE 0.0 END +
							CASE WHEN COUNT(*) FILTER (WHERE EXTRACT(DOW FROM movement_date) = 2) > 0 THEN
								-(COUNT(*) FILTER (WHERE EXTRACT(DOW FROM movement_date) = 2)::FLOAT/COUNT(*)) * LN(COUNT(*) FILTER (WHERE EXTRACT(DOW FROM movement_date) = 2)::FLOAT/COUNT(*))
								ELSE 0.0 END +
							CASE WHEN COUNT(*) FILTER (WHERE EXTRACT(DOW FROM movement_date) = 3) > 0 THEN
								-(COUNT(*) FILTER (WHERE EXTRACT(DOW FROM movement_date) = 3)::FLOAT/COUNT(*)) * LN(COUNT(*) FILTER (WHERE EXTRACT(DOW FROM movement_date) = 3)::FLOAT/COUNT(*))
								ELSE 0.0 END +
							CASE WHEN COUNT(*) FILTER (WHERE EXTRACT(DOW FROM movement_date) = 4) > 0 THEN
								-(COUNT(*) FILTER (WHERE EXTRACT(DOW FROM movement_date) = 4)::FLOAT/COUNT(*)) * LN(COUNT(*) FILTER (WHERE EXTRACT(DOW FROM movement_date) = 4)::FLOAT/COUNT(*))
								ELSE 0.0 END +
							CASE WHEN COUNT(*) FILTER (WHERE EXTRACT(DOW FROM movement_date) = 5) > 0 THEN
								-(COUNT(*) FILTER (WHERE EXTRACT(DOW FROM movement_date) = 5)::FLOAT/COUNT(*)) * LN(COUNT(*) FILTER (WHERE EXTRACT(DOW FROM movement_date) = 5)::FLOAT/COUNT(*))
								ELSE 0.0 END +
							CASE WHEN COUNT(*) FILTER (WHERE EXTRACT(DOW FROM movement_date) = 6) > 0 THEN
								-(COUNT(*) FILTER (WHERE EXTRACT(DOW FROM movement_date) = 6)::FLOAT/COUNT(*)) * LN(COUNT(*) FILTER (WHERE EXTRACT(DOW FROM movement_date) = 6)::FLOAT/COUNT(*))
								ELSE 0.0 END
						) / LN(7.0)
					ELSE 0.0
				END AS weekday_concentration,
				NULL::FLOAT AS trend_strength,
				NULL::FLOAT AS growth_indicator
			FROM (
				-- movements of either sign (a reversal signed by SHKZG is negative), as in the statistics
				SELECT material_id, movement_date, TRIM((%s)::VARCHAR) AS movement_type
				FROM %s
				WHERE movement_date IS NOT NULL AND quantity IS NOT NULL AND quantity <> 0
				  AND movement_date >= (SELECT MAX(movement_date) FROM %s)
				                       - (INTERVAL '1 day' * %lld)
			) gm
			INNER JOIN filtered_materials fm ON gm.material_id = fm.material_id
			GROUP BY gm.material_id
			HAVING COUNT(*) >= 3
		),
		normalized_features AS (
			SELECT
				fe.material_id,
				fe.num_observations,
				COALESCE((fe.features.mean - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'mean' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'mean' LIMIT 1), 0.0), 0.0) AS mean_z,
				COALESCE((fe.features.median - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'median' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'median' LIMIT 1), 0.0), 0.0) AS median_z,
				COALESCE((fe.features.variance - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'variance' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'variance' LIMIT 1), 0.0), 0.0) AS variance_z,
				COALESCE((fe.features.standard_deviation - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'standard_deviation' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'standard_deviation' LIMIT 1), 0.0), 0.0) AS std_z,
				COALESCE((fe.features.linear_trend__slope - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'linear_trend__slope' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'linear_trend__slope' LIMIT 1), 0.0), 0.0) AS slope_z,
				COALESCE((fe.features.linear_trend__intercept - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'linear_trend__intercept' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'linear_trend__intercept' LIMIT 1), 0.0), 0.0) AS intercept_z,
				COALESCE((fe.features.sum_values - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'sum_values' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'sum_values' LIMIT 1), 0.0), 0.0) AS sum_z,
				COALESCE((fe.features.length - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'length' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'length' LIMIT 1), 0.0), 0.0) AS length_z,
				COALESCE((fe.features.first_location_of_maximum - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'first_location_of_maximum' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'first_location_of_maximum' LIMIT 1), 0.0), 0.0) AS first_max_z,
				COALESCE((fe.features.last_location_of_maximum - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'last_location_of_maximum' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'last_location_of_maximum' LIMIT 1), 0.0), 0.0) AS last_max_z,
				COALESCE((fe.features.coefficient_variation - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'coefficient_variation' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'coefficient_variation' LIMIT 1), 0.0), 0.0) AS cv_z,
				COALESCE((fe.features.skewness - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'skewness' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'skewness' LIMIT 1), 0.0), 0.0) AS skew_z,
				COALESCE((fe.features.kurtosis - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'kurtosis' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'kurtosis' LIMIT 1), 0.0), 0.0) AS kurt_z,
				COALESCE((fe.features.range - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'range' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'range' LIMIT 1), 0.0), 0.0) AS range_z,
				COALESCE((fe.features.ratio_beyond_r_sigma__r_1 - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'ratio_beyond_r_sigma__r_1' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'ratio_beyond_r_sigma__r_1' LIMIT 1), 0.0), 0.0) AS ratio_z,
				COALESCE((fe.features.approximate_entropy - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'approximate_entropy' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'approximate_entropy' LIMIT 1), 0.0), 0.0) AS approx_ent_z,
				COALESCE((fe.features.sample_entropy - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'sample_entropy' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'sample_entropy' LIMIT 1), 0.0), 0.0) AS sample_ent_z,
				COALESCE((fe.features.benford_correlation - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'benford_correlation' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'benford_correlation' LIMIT 1), 0.0), 0.0) AS benford_z)"
	// Split string literal to stay under MSVC's 16KB per-token limit (C2026)
	R"(,
				COALESCE((fe.features.fft_coefficient__attr_real__coeff_0 - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'fft_coefficient__attr_real__coeff_0' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'fft_coefficient__attr_real__coeff_0' LIMIT 1), 0.0), 0.0) AS fft_r0_z,
				COALESCE((fe.features.fft_coefficient__attr_imag__coeff_0 - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'fft_coefficient__attr_imag__coeff_0' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'fft_coefficient__attr_imag__coeff_0' LIMIT 1), 0.0), 0.0) AS fft_i0_z,
				COALESCE((fe.features.fft_coefficient__attr_real__coeff_1 - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'fft_coefficient__attr_real__coeff_1' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'fft_coefficient__attr_real__coeff_1' LIMIT 1), 0.0), 0.0) AS fft_r1_z,
				COALESCE((fe.features.fft_coefficient__attr_imag__coeff_1 - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'fft_coefficient__attr_imag__coeff_1' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'fft_coefficient__attr_imag__coeff_1' LIMIT 1), 0.0), 0.0) AS fft_i1_z,
				COALESCE((fe.features.fft_coefficient__attr_real__coeff_2 - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'fft_coefficient__attr_real__coeff_2' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'fft_coefficient__attr_real__coeff_2' LIMIT 1), 0.0), 0.0) AS fft_r2_z,
				COALESCE((fe.features.fft_coefficient__attr_imag__coeff_2 - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'fft_coefficient__attr_imag__coeff_2' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'fft_coefficient__attr_imag__coeff_2' LIMIT 1), 0.0), 0.0) AS fft_i2_z,
				COALESCE((fe.features.spectral_centroid - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'spectral_centroid' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'spectral_centroid' LIMIT 1), 0.0), 0.0) AS fft_mean_z,
				COALESCE((fe.features.spectral_variance - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'spectral_variance' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'spectral_variance' LIMIT 1), 0.0), 0.0) AS fft_var_z,
				COALESCE((fe.features.autocorrelation__week_1 - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'autocorrelation__week_1' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'autocorrelation__week_1' LIMIT 1), 0.0), 0.0) AS ac1_z,
				COALESCE((fe.features.autocorrelation__week_2 - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'autocorrelation__week_2' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'autocorrelation__week_2' LIMIT 1), 0.0), 0.0) AS ac7_z,
				COALESCE((fe.features.autocorrelation__week_4 - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'autocorrelation__week_4' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'autocorrelation__week_4' LIMIT 1), 0.0), 0.0) AS ac14_z,
				COALESCE((fe.features.autocorrelation__week_8 - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'autocorrelation__week_8' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'autocorrelation__week_8' LIMIT 1), 0.0), 0.0) AS ac28_z,
				COALESCE((p2c.issue_ratio - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'movement_type_issue_ratio' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'movement_type_issue_ratio' LIMIT 1), 0.0), 0.0) AS issue_ratio_z,
				COALESCE((p2c.reversal_ratio - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'movement_type_reversal_ratio' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'movement_type_reversal_ratio' LIMIT 1), 0.0), 0.0) AS reversal_ratio_z,
				COALESCE((p2c.weekend_ratio - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'weekday_weekend_ratio' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'weekday_weekend_ratio' LIMIT 1), 0.0), 0.0) AS weekend_ratio_z,
				COALESCE((p2c.weekday_concentration - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'weekday_concentration' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'weekday_concentration' LIMIT 1), 0.0), 0.0) AS weekday_conc_z,
				COALESCE((CASE
					WHEN fe.features.mean IS NULL OR fe.features.linear_trend__slope IS NULL THEN NULL
					WHEN ABS(fe.features.mean) > 1e-8 THEN
						ABS(fe.features.linear_trend__slope) / ABS(fe.features.mean)
					ELSE 0.0
				END - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'lifecycle_trend_strength' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'lifecycle_trend_strength' LIMIT 1), 0.0), 0.0) AS trend_strength_z,
				COALESCE((CASE
					WHEN fe.features.mean IS NULL OR fe.features.linear_trend__slope IS NULL THEN NULL
					WHEN ABS(fe.features.mean) > 1e-8 THEN
						SIGN(fe.features.linear_trend__slope) *
						LEAST(1.0, ABS(fe.features.linear_trend__slope) / ABS(fe.features.mean))
					ELSE 0.0
				END - (SELECT COALESCE(mean_value, 0.0) FROM statistics_lookup WHERE feature_name = 'lifecycle_growth_indicator' LIMIT 1)) / NULLIF((SELECT COALESCE(std_value, 1.0) FROM statistics_lookup WHERE feature_name = 'lifecycle_growth_indicator' LIMIT 1), 0.0), 0.0) AS growth_indicator_z
			FROM feature_extraction fe
			LEFT JOIN phase2c_features p2c ON fe.material_id = p2c.material_id
		),
		raw_embedding_vectors AS (
			SELECT
				material_id,
				ARRAY[
					COALESCE(mean_z, 0.0), COALESCE(median_z, 0.0), COALESCE(variance_z, 0.0), COALESCE(std_z, 0.0),
					COALESCE(slope_z, 0.0), COALESCE(intercept_z, 0.0), COALESCE(sum_z, 0.0), COALESCE(length_z, 0.0),
					COALESCE(first_max_z, 0.0), COALESCE(last_max_z, 0.0),
					COALESCE(cv_z, 0.0), COALESCE(skew_z, 0.0), COALESCE(kurt_z, 0.0), COALESCE(range_z, 0.0),
					COALESCE(ratio_z, 0.0), COALESCE(approx_ent_z, 0.0), COALESCE(sample_ent_z, 0.0), COALESCE(benford_z, 0.0),
					COALESCE(fft_r0_z, 0.0), COALESCE(fft_i0_z, 0.0), COALESCE(fft_r1_z, 0.0), COALESCE(fft_i1_z, 0.0),
					COALESCE(fft_r2_z, 0.0), COALESCE(fft_i2_z, 0.0), COALESCE(fft_mean_z, 0.0), COALESCE(fft_var_z, 0.0),
					COALESCE(ac1_z, 0.0), COALESCE(ac7_z, 0.0), COALESCE(ac14_z, 0.0), COALESCE(ac28_z, 0.0),
					0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0,
					0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0,
					0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0,
					0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0,
					0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0,
					0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0,
					0.0, 0.0,
					COALESCE(issue_ratio_z, 0.0), COALESCE(reversal_ratio_z, 0.0),
					COALESCE(weekend_ratio_z, 0.0), COALESCE(weekday_conc_z, 0.0),
					COALESCE(trend_strength_z, 0.0), COALESCE(growth_indicator_z, 0.0),
					0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0,
					0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0,
					0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0
				]::FLOAT[128] AS raw_embedding
			FROM normalized_features
		),
		l2_normalization AS (
			-- list functions, not UNNEST: DuckDB 1.5.6 cannot unnest a FLOAT[128] array in FROM
			SELECT material_id, raw_embedding::FLOAT[] AS e,
			       sqrt(list_dot_product(raw_embedding::FLOAT[], raw_embedding::FLOAT[])) AS l2_norm
			FROM raw_embedding_vectors
		),
		normalized_embedding_vectors AS (
			SELECT material_id,
			       (CASE WHEN l2_norm > 1e-8 THEN list_transform(e, lambda v: v / l2_norm) ELSE e END)::FLOAT[128]
			           AS transactional_embedding
			FROM l2_normalization
		)
		SELECT
			material_id,
			transactional_embedding
		FROM normalized_embedding_vectors
	)",
	                                QuoteSQLStringLiteral(movements_table), time_window_days, batch_size, batch_size,
	                                batch_size, batch_offset, QuoteSQLStringLiteral(movements_table), time_window_days,
	                                batch_size, batch_offset, movement_type_expr,
	                                FormatSQLIdentifierPath(movements_table),
	                                FormatSQLIdentifierPath(movements_table), time_window_days);

	return ParseSubquery(sql, context, "Failed to parse compute_transactional_embeddings query");
}

//------------------------------------------------------------------------------
// Module Registration
//------------------------------------------------------------------------------

void RegisterTransactionalEmbeddingFunctions(ExtensionLoader &loader) {
	// compute_transactional_embeddings
	TableFunction compute_trans("compute_transactional_embeddings", {}, nullptr, nullptr);
	compute_trans.bind_replace = ComputeTransactionalEmbeddingsBindReplace;
	FunctionDescription desc;
	desc.description = "Computes 128-dimensional transactional embeddings from goods movements (material_id, movement_date, "
	                   "quantity[, movement_type]) and returns them (it does not write to material_embeddings): 30 "
	                   "time-series features of the weekly series (positions 0-29, from anofox_forecast) and six ERP "
	                   "features (92-97), each a z-score against transactional_embedding_statistics (fill it with "
	                   "recompute_embedding_statistics), then scaled to length 1; the other positions are 0. Needs "
	                   "anofox_forecast (INSTALL/LOAD anofox_forecast FROM community). Volume features count: the same "
	                   "pattern at another volume is not close. Supports batched computation via batch_size and batch_offset.";
	desc.examples    = {"SELECT * FROM compute_transactional_embeddings();",
	                    "SELECT * FROM compute_transactional_embeddings(movements_table := 'sap_mseg', time_window_days := 365);",
	                    "SELECT * FROM compute_transactional_embeddings(batch_size := 1000, batch_offset := 0);"};
	desc.categories  = {"embeddings", "transactional"};
	AddDocumentedNamedParameters(compute_trans, desc, {},
	                             {{"movements_table", LogicalType::VARCHAR}, {"time_window_days", LogicalType::BIGINT},
	                              {"batch_size", LogicalType::BIGINT}, {"batch_offset", LogicalType::BIGINT}});
	CreateTableFunctionInfo info(compute_trans);
	info.descriptions.push_back(std::move(desc));
	duckdb_compat::NameFunctionsFromDescriptions(info);
	loader.RegisterFunction(std::move(info));
}

} // namespace anofox
} // namespace duckdb
