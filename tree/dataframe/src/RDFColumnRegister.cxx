/*************************************************************************
 * Copyright (C) 1995-2021, Rene Brun and Fons Rademakers.               *
 * All rights reserved.                                                  *
 *                                                                       *
 * For the licensing terms see $ROOTSYS/LICENSE.                         *
 * For the list of contributors see $ROOTSYS/README/CREDITS.             *
 *************************************************************************/

#include "ROOT/RDF/RColumnRegister.hxx"
#include "ROOT/RDF/RDefineBase.hxx"
#include "ROOT/RDF/RDefineReader.hxx"
#include "ROOT/RDF/RLoopManager.hxx"
#include "ROOT/RDF/RVariationBase.hxx"
#include "ROOT/RDF/RVariationsDescription.hxx"
#include "ROOT/RDF/RVariationReader.hxx"
#include "ROOT/RDF/Utils.hxx" // IsStrInVec

#include <cassert>
#include <set>

namespace ROOT {
namespace Internal {
namespace RDF {

RColumnRegister::RColumnRegister(ROOT::Detail::RDF::RLoopManager *lm)
   : fLoopManager(lm),
     fVariations(std::make_shared<const VariationsMap_t>()),
     fDefines(std::make_shared<const DefinesMap_t>()),
     fAliases(std::make_shared<const AliasesMap_t>())
{
   // TODO: The RLoopManager could be taken by reference.
   // We cannot do it now because it would prevent RColumRegister from
   // being copiable, and that is currently done.
   assert(fLoopManager != nullptr);
}

////////////////////////////////////////////////////////////////////////////
/// \brief Return the list of the names of defined columns (no aliases).
std::vector<std::string_view> RColumnRegister::BuildDefineNames() const
{
   std::vector<std::string_view> names;
   names.reserve(fDefines->size());
   for (const auto &kv : *fDefines) {
      names.push_back(kv.first);
   }
   return names;
}

////////////////////////////////////////////////////////////////////////////
/// \brief Return the RDefine for the requested column name, or nullptr.
RDFDetail::RDefineBase *RColumnRegister::GetDefine(std::string_view colName) const
{
   auto it = std::find_if(fDefines->begin(), fDefines->end(),
                          [&colName](const DefinesMap_t::value_type &kv) { return kv.first == colName; });
   return it == fDefines->end() ? nullptr : &it->second->GetDefine();
}

////////////////////////////////////////////////////////////////////////////
/// \brief Check if the provided name is tracked in the names list
bool RColumnRegister::IsDefineOrAlias(std::string_view name) const
{
   return IsDefine(name) || IsAlias(name);
}

////////////////////////////////////////////////////////////////////////////
/// \brief Add a new defined column.
/// Registers the pair (columnName, columnReader) with the current RDataFrame,
/// then keeps a reference to the inserted objects to keep track of the
/// available columns for this node. Internally it recreates the collection with
/// the new column, and swaps it with the old one.
void RColumnRegister::AddDefine(std::shared_ptr<RDFDetail::RDefineBase> define)
{
   const auto colIt = fLoopManager->GetColumnNamesCache().Insert(define->GetName());

   // A Redefine can shadow an alias of the same name (see RInterface::Redefine): from this node of the computation
   // graph on, the name refers to the new Define and is no longer an alias. This preserves the invariant that in any
   // given node a name is either an alias or a Define, never both. Define/DefinePerSample/DefaultValueFor reject
   // collisions with existing aliases upstream, so the alias entry can only be dropped on Redefine code paths.
   std::shared_ptr<AliasesMap_t> newAliases;
   if (IsAlias(*colIt)) {
      newAliases = std::make_shared<AliasesMap_t>(*fAliases);
      newAliases->erase(std::remove_if(newAliases->begin(), newAliases->end(),
                                       [&colIt](const AliasesMap_t::value_type &kv) { return kv.first == *colIt; }),
                        newAliases->end());
   }

   auto insertion_defs = fLoopManager->GetUniqueDefinesWithReaders().insert(
      {*colIt, std::make_unique<ROOT::Internal::RDF::RDefinesWithReaders>(define, fLoopManager->GetNSlots(),
                                                                          fLoopManager->GetColumnNamesCache())});

   auto newDefines = std::make_shared<DefinesMap_t>(*fDefines);
   // Structured bindings cannot be used in lambda captures (until C++20)
   // so we explicitly define variable names here
   const auto &colAndDefIt = insertion_defs.first;
   // If there is a Redefine, we need to reinsert the new pointer to the readers into the same element
   if (auto previousDefIt =
          std::find_if(newDefines->begin(), newDefines->end(),
                       [&colAndDefIt](const DefinesMap_t::value_type &kv) { return kv.first == colAndDefIt->first; });
       previousDefIt != newDefines->end()) {
      previousDefIt->second = colAndDefIt->second.get();
   } else {
      newDefines->push_back({colAndDefIt->first, colAndDefIt->second.get()});
   }
   fDefines = std::move(newDefines);
   // If a Redefine shadowed an alias, commit the alias map without the shadowed entry
   if (newAliases)
      fAliases = std::move(newAliases);
}

////////////////////////////////////////////////////////////////////////////
/// \brief Register a new systematic variation.
void RColumnRegister::AddVariation(std::shared_ptr<RVariationBase> variation)
{
   auto newVariations = std::make_shared<VariationsMap_t>(*fVariations);
   const std::vector<std::string> &colNames = variation->GetColumnNames();

   // Cache column names for this variation and store views for later use
   for (const auto &colName : colNames) {
      auto colIt = fLoopManager->GetColumnNamesCache().Insert(colName);
      auto [colAndVariationsIt, _2] = fLoopManager->GetUniqueVariationsWithReaders().insert(
         {*colIt, std::make_unique<ROOT::Internal::RDF::RVariationsWithReaders>(variation, fLoopManager->GetNSlots())});
      newVariations->insert({colAndVariationsIt->first, colAndVariationsIt->second.get()});
   }

   fVariations = std::move(newVariations);
}

////////////////////////////////////////////////////////////////////////////
/// \brief Get the names of the variations that directly provide alternative values for this column.
std::vector<std::string> RColumnRegister::GetVariationsFor(const std::string &column) const
{
   std::vector<std::string> variations;
   auto range = fVariations->equal_range(column);
   for (auto it = range.first; it != range.second; ++it)
      for (const auto &variationName : it->second->GetVariation().GetVariationNames())
         variations.emplace_back(variationName);

   return variations;
}

////////////////////////////////////////////////////////////////////////////
/// \brief Get the names of all variations that directly or indirectly affect a given column.
///
/// This list includes variations applied to the column as well as variations applied to other
/// columns on which the value of this column depends (typically via a Define expression).
std::vector<std::string> RColumnRegister::GetVariationDeps(const std::string &column) const
{
   return GetVariationDeps(std::vector<std::string>{column});
}

////////////////////////////////////////////////////////////////////////////
/// \brief Get the names of all variations that directly or indirectly affect the specified columns.
///
/// This list includes variations applied to the columns as well as variations applied to other
/// columns on which the value of any of these columns depend (typically via Define expressions).
std::vector<std::string> RColumnRegister::GetVariationDeps(const std::vector<std::string> &columns) const
{
   // here we assume that columns do not contain aliases, they must have already been resolved
   std::set<std::string> variationNames;

   for (const auto &col : columns) {
      const auto &variations = GetVariationsFor(col);
      for (const auto &var : variations)
         variationNames.insert(var);

      // For Define'd columns, add the systematic variations they depend on to the set
      auto defineIt = std::find_if(fDefines->begin(), fDefines->end(),
                                   [&col](const DefinesMap_t::value_type &kv) { return kv.first == col; });
      if (defineIt != fDefines->end()) {
         for (const auto &v : defineIt->second->GetDefine().GetVariations())
            variationNames.insert(v);
      }

      // Aliases behave like Define(aliasName, aliasedColumn): they also depend on the systematic variations of the
      // column they resolve to (which might be another alias, e.g. one carrying its own variations)
      if (IsAlias(col)) {
         for (const auto &v : GetVariationDeps({std::string(GetAliasTarget(col))}))
            variationNames.insert(v);
      }
   }

   return {variationNames.begin(), variationNames.end()};
}

////////////////////////////////////////////////////////////////////////////
/// \brief Return the RVariationsWithReaders object that handles the specified variation of the specified column, or
/// null.
RVariationsWithReaders *
RColumnRegister::FindVariationAndReaders(const std::string &colName, const std::string &variationName)
{
   auto range = fVariations->equal_range(colName);
   if (range.first == fVariations->end())
      return nullptr;
   for (auto it = range.first; it != range.second; ++it) {
      if (IsStrInVec(variationName, it->second->GetVariation().GetVariationNames()))
         return it->second;
   }

   return nullptr;
}

ROOT::RDF::RVariationsDescription RColumnRegister::BuildVariationsDescription() const
{
   std::set<const RVariationBase *> uniqueVariations;
   for (auto &e : *fVariations)
      uniqueVariations.insert(&e.second->GetVariation());

   const std::vector<const RVariationBase *> variations(uniqueVariations.begin(), uniqueVariations.end());
   return ROOT::RDF::RVariationsDescription{variations};
}

////////////////////////////////////////////////////////////////////////////
/// \brief Add a new alias to the ledger.
/// Registers the strings alias, colName with the current RDataFrame, then uses
/// references to those string to create the new pair for the collection of
/// aliases of this node.
void RColumnRegister::AddAlias(std::string_view alias, std::string_view colName)
{
   // at this point validation of alias and colName has already happened, we trust that
   // this is a new, valid alias.
   auto &colNamesCache = fLoopManager->GetColumnNamesCache();
   auto aliasIt = colNamesCache.Insert(std::string(alias));
   auto colIt = colNamesCache.Insert(std::string(colName));

   auto newAliases = std::make_shared<AliasesMap_t>(*fAliases);
   // If an alias was already present we need to substitute it with the new one
   if (auto previousAliasIt =
          std::find_if(newAliases->begin(), newAliases->end(),
                       [&aliasIt](const AliasesMap_t::value_type &kv) { return kv.first == *aliasIt; });
       previousAliasIt != newAliases->end()) {
      previousAliasIt->second = ResolveAlias(*colIt);
   } else {
      newAliases->push_back({*aliasIt, ResolveAlias(*colIt)});
   }

   fAliases = std::move(newAliases);
}

////////////////////////////////////////////////////////////////////////////
/// \brief Return true if the given column name is an existing alias.
bool RColumnRegister::IsAlias(std::string_view name) const
{
   return std::find_if(fAliases->begin(), fAliases->end(),
                       [&name](const AliasesMap_t::value_type &kv) { return kv.first == name; }) != fAliases->end();
}

////////////////////////////////////////////////////////////////////////////////
/// \brief Return true if the given column name is an existing defined column.
bool RColumnRegister::IsDefine(std::string_view name) const
{
   return std::find_if(fDefines->begin(), fDefines->end(),
                       [&name](const DefinesMap_t::value_type &kv) { return kv.first == name; }) != fDefines->end();
}

////////////////////////////////////////////////////////////////////////////
/// \brief Return the name that `alias` maps to in a single step, or `alias` itself if it is not an alias.
/// Does not resolve `#var` size-column aliases and does not follow alias chains.
std::string_view RColumnRegister::GetAliasTarget(std::string_view alias) const
{
   if (auto it = std::find_if(fAliases->begin(), fAliases->end(),
                              [&alias](const AliasesMap_t::value_type &kv) { return kv.first == alias; });
       it != fAliases->end())
      return it->second;

   return alias; // not an alias
}

std::string_view RColumnRegister::ResolveSizeOfAlias(std::string_view name) const
{
   // #var is an alias for R_rdf_sizeof_var
   if (name.size() > 1 && name[0] == '#') {
      std::string sizeof_colname{"R_rdf_sizeof_"};
      sizeof_colname.append(name.substr(1));
      auto colIt = fLoopManager->GetColumnNamesCache().Insert(sizeof_colname);
      return *colIt;
   }

   return name;
}

////////////////////////////////////////////////////////////////////////////
/// \brief Return the name of the column that should be read to get the value of `alias`.
///
/// Alias chains are followed, but the traversal stops at names that "own" their value and therefore are not
/// transparent renames: Define'd columns and aliases that carry systematic variations (which behave like
/// Define(aliasName, aliasedColumn) + Vary(aliasName, ...) from that node of the computation graph on).
/// Returns the input in case it's not an alias.
/// Expands `#%var` to `R_rdf_sizeof_var` (the #%var columns are implicitly-defined aliases).
std::string_view RColumnRegister::ResolveAlias(std::string_view alias) const
{
   alias = ResolveSizeOfAlias(alias);

   while (IsAlias(alias) && GetVariationsFor(std::string(alias)).empty())
      alias = GetAliasTarget(alias);

   return alias;
}

////////////////////////////////////////////////////////////////////////////
/// \brief Return the name of the data source column or Define that `alias` ultimately refers to.
///
/// Like ResolveAlias, but alias chains are followed completely, ignoring any Define or systematic variations
/// attached to intermediate names. This is the flavour of alias resolution to use when only the *type* of the
/// column is needed (e.g. the type of an alias is the type of the column it ultimately points to, even if the
/// alias carries systematic variations).
/// Returns the input in case it's not an alias.
/// Expands `#%var` to `R_rdf_sizeof_var` (the #%var columns are implicitly-defined aliases).
std::string_view RColumnRegister::ResolveAliasFully(std::string_view alias) const
{
   alias = ResolveSizeOfAlias(alias);

   while (IsAlias(alias))
      alias = GetAliasTarget(alias);

   return alias;
}

/// Return a RDefineReader or a RVariationReader, or nullptr if not available.
/// If requestedType does not match the actual type of the Define or Variation, an exception is thrown.
RDFDetail::RColumnReaderBase *RColumnRegister::GetReader(unsigned int slot, const std::string &colName,
                                                         const std::string &variationName,
                                                         const std::type_info &requestedType)
{
   // try variations first
   if (variationName != "nominal") {
      auto *variationAndReaders = FindVariationAndReaders(colName, variationName);
      if (variationAndReaders != nullptr) {
         const auto &actualType = variationAndReaders->GetVariation().GetTypeId();
         CheckReaderTypeMatches(actualType, requestedType, colName);
         return &variationAndReaders->GetReader(slot, colName, variationName);
      }
   }

   // otherwise try defines
   auto it = std::find_if(fDefines->begin(), fDefines->end(),
                          [&colName](const DefinesMap_t::value_type &kv) { return kv.first == colName; });
   if (it != fDefines->end()) {
      const auto &actualType = it->second->GetDefine().GetTypeId();
      CheckReaderTypeMatches(actualType, requestedType, colName);
      return &it->second->GetReader(slot, variationName);
   }

   // otherwise, if the name is an alias, the value is that of the column it points to (the target can itself be an
   // alias, e.g. one carrying systematic variations: we recurse one step at a time so that variations registered
   // under intermediate alias names are found)
   if (IsAlias(colName))
      return GetReader(slot, std::string(GetAliasTarget(colName)), variationName, requestedType);

   return nullptr;
}

/// Return a RDefineReader or a RVariationReader, or nullptr if not available.
/// No type checking is done on the requested reader.
RDFDetail::RColumnReaderBase *
RColumnRegister::GetReaderUnchecked(unsigned int slot, const std::string &colName, const std::string &variationName)
{
   // try variations first
   if (variationName != "nominal") {
      if (auto *variationAndReaders = FindVariationAndReaders(colName, variationName)) {
         return &variationAndReaders->GetReader(slot, colName, variationName);
      }
   }

   // otherwise try defines
   if (auto it =
          std::find_if(fDefines->begin(), fDefines->end(), [&colName](const auto &kv) { return kv.first == colName; });
       it != fDefines->end()) {
      return &it->second->GetReader(slot, variationName);
   }

   // otherwise, if the name is an alias, the value is that of the column it points to (see GetReader)
   if (IsAlias(colName))
      return GetReaderUnchecked(slot, std::string(GetAliasTarget(colName)), variationName);

   return nullptr;
}

} // namespace RDF
} // namespace Internal
} // namespace ROOT

std::vector<std::string_view> ROOT::Internal::RDF::RColumnRegister::GenerateColumnNames() const
{
   std::vector<std::string_view> ret;
   ret.reserve(fDefines->size() + fAliases->size());
   for (const auto &kv : *fDefines)
      ret.push_back(kv.first);
   for (const auto &kv : *fAliases)
      ret.push_back(kv.first);
   return ret;
}
