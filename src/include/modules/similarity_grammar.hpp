//===----------------------------------------------------------------------===//
//                         anofox-similarity
//
// modules/similarity_grammar.hpp
//
// DuckDB 2.0+ PEG GrammarExtension and legacy DialectExtension alias
// ("similarity"). Compiles to a clean no-op when
// ANOFOX_SIMILARITY_HAS_PEG_GRAMMAR == 0 (DuckDB 1.5.6).
//===----------------------------------------------------------------------===//

#pragma once

#ifndef ANOFOX_SIMILARITY_HAS_PEG_GRAMMAR
#define ANOFOX_SIMILARITY_HAS_PEG_GRAMMAR 0
#endif

#if ANOFOX_SIMILARITY_HAS_PEG_GRAMMAR
#include "duckdb/parser/grammar_change.hpp"
#endif

namespace duckdb {

class DatabaseInstance;
class ExtensionLoader;

namespace anofox {

void RegisterSimilarityPegGrammar(ExtensionLoader &loader);
void RegisterSimilarityPegGrammar(DatabaseInstance &db);
bool HasSimilarityPegGrammarSupport();

#if ANOFOX_SIMILARITY_HAS_PEG_GRAMMAR
vector<GrammarChange> BuildSimilarityGrammarChanges();
#endif

} // namespace anofox
} // namespace duckdb
