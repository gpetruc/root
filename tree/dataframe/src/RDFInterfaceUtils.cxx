// Author: Enrico Guiraud, Danilo Piparo CERN  02/2018

/*************************************************************************
 * Copyright (C) 1995-2018, Rene Brun and Fons Rademakers.               *
 * All rights reserved.                                                  *
 *                                                                       *
 * For the licensing terms see $ROOTSYS/LICENSE.                         *
 * For the list of contributors see $ROOTSYS/README/CREDITS.             *
 *************************************************************************/

#include <ROOT/RDataSource.hxx>
#include <ROOT/RTTreeDS.hxx>
#include <ROOT/RDF/InterfaceUtils.hxx>
#include <ROOT/RDF/RColumnRegister.hxx>
#include <ROOT/RDF/RDisplay.hxx>
#include <ROOT/RDF/RJittedDefine.hxx>
#include <ROOT/RDF/RJittedFilter.hxx>
#include <ROOT/RDF/RJittedVariation.hxx>
#include <ROOT/RDF/RLoopManager.hxx>
#include "ROOT/RLogger.hxx"
#include <ROOT/RDF/RNodeBase.hxx>
#include <ROOT/RDF/Utils.hxx>
#include <string_view>
#include <TBranch.h>
#include <TClass.h>
#include <TClassEdit.h>
#include <TDataType.h>
#include <TError.h>
#include <TFunction.h>
#include <TInterpreter.h>
#include <TLeaf.h>
#include <TMethodArg.h>
#include <TObjArray.h>
#include <TPRegexp.h>
#include <TROOT.h>
#include <TString.h>
#include <TTree.h>
#include <TVirtualMutex.h>

// pragma to disable warnings on Rcpp which have
// so many noise compiling
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Woverloaded-virtual"
#pragma GCC diagnostic ignored "-Wshadow"
#endif
#include "exprtk.hpp"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include <algorithm>
#include <cassert>
#include <cctype>
#include <cerrno>
#include <cstdlib>  // for size_t
#include <iterator> // for back_insert_iterator
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <typeinfo>
#include <unordered_map>
#include <unordered_set>
#include <utility> // for pair
#include <vector>

namespace ROOT::Detail::RDF {
class RDefineBase;
}

namespace {
using ROOT::Internal::RDF::IsStrInVec;
using ROOT::RDF::ColumnNames_t;

/// A string expression such as those passed to Filter and Define, digested to a standardized form
struct ParsedExpression {
   /// The string expression with the dummy variable names in fVarNames in place of the original column names
   std::string fExpr;
   /// The list of valid column names that were used in the original string expression.
   /// Duplicates are removed and column aliases (created with Alias calls) are resolved.
   ColumnNames_t fUsedCols;
   /// The list of variable names used in fExpr, with same ordering and size as fUsedCols
   ColumnNames_t fVarNames;
};

/// Look at expression `expr` and return a pair of (column names used, aliases used)
std::pair<ColumnNames_t, ColumnNames_t> FindUsedColsAndAliases(const std::string &expr,
                                                               const ROOT::Internal::RDF::RColumnRegister &colRegister,
                                                               const ColumnNames_t &dataSourceColNames)
{
   exprtk::lexer::generator tokens;
   const auto tokensOk = tokens.process(expr);
   if (!tokensOk) {
      const auto msg = "Failed to tokenize expression:\n" + expr + "\n\nMake sure it is valid C++.";
      throw std::runtime_error(msg);
   }

   std::unordered_set<std::string> usedCols;
   std::unordered_set<std::string> usedAliases;

   // iterate over tokens in expression and fill usedCols and usedAliases
   const auto nTokens = tokens.size();
   const auto kSymbol = exprtk::lexer::token::e_symbol;
   for (auto i = 0u; i < nTokens; ++i) {
      const auto &tok = tokens[i];
      // exprtk::lexer classifies '&' as e_symbol for some reason
      if (tok.type != kSymbol || tok.value == "&" || tok.value == "|") {
         // token is not a potential variable name, skip it
         continue;
      }
      // Skip symbols that are member accesses (obj.method) — they are not column references.
      // exprtk::lexer does not produce dot-prefixed tokens, so the token immediately before a method
      // name is always the literal "." token when it is a member access.
      if (i > 0 && tokens[i - 1].value == ".") {
         continue;
      }

      ColumnNames_t potentialColNames({tok.value});

      // if token is the start of a dot chain (a.b.c...), a.b, a.b.c etc. are also potential column names
      auto dotChainKeepsGoing = [&](unsigned int _i) {
         return _i + 2 <= nTokens && tokens[_i + 1].value == "." && tokens[_i + 2].type == kSymbol;
      };
      while (dotChainKeepsGoing(i)) {
         potentialColNames.emplace_back(potentialColNames.back() + "." + tokens[i + 2].value);
         i += 2; // consume the tokens we looked at
      }

      // in an expression such as `a.b`, if `a` is a column alias add it to `usedAliases` and
      // replace the alias with the real column name in `potentialColNames`.
      const auto maybeAnAlias = potentialColNames[0]; // intentionally a copy as we'll modify potentialColNames later
      const auto &resolvedAlias = colRegister.ResolveAlias(maybeAnAlias);
      if (resolvedAlias != maybeAnAlias) { // this is an alias
         usedAliases.insert(maybeAnAlias);
         for (auto &s : potentialColNames)
            s.replace(0, maybeAnAlias.size(), resolvedAlias);
      }

      // find the longest potential column name that is an actual column name
      // (potential columns are sorted by length, so we search from the end to find the longest)
      auto isRDFColumn = [&](const std::string &col) {
         if (colRegister.IsDefineOrAlias(col) || IsStrInVec(col, dataSourceColNames))
            return true;
         return false;
      };
      const auto longestRDFColMatch = std::find_if(potentialColNames.crbegin(), potentialColNames.crend(), isRDFColumn);
      if (longestRDFColMatch != potentialColNames.crend())
         usedCols.insert(*longestRDFColMatch);
   }

   return {{usedCols.begin(), usedCols.end()}, {usedAliases.begin(), usedAliases.end()}};
}

/// Substitute each '.' in a string with '\.'
std::string EscapeDots(const std::string &s)
{
   TString out(s);
   TPRegexp dot("\\.");
   dot.Substitute(out, "\\.", "g");
   return std::string(std::move(out));
}

TString ResolveAliases(const TString &expr, const ColumnNames_t &usedAliases,
                              const ROOT::Internal::RDF::RColumnRegister &colRegister)
{
   TString out(expr);

   for (const auto &alias : usedAliases) {
      const auto &col = colRegister.ResolveAlias(alias);
      TPRegexp replacer("(?<!\\.)\\b" + EscapeDots(alias) + "\\b");
      replacer.Substitute(out, col.data(), "g");
   }

   return out;
}

ParsedExpression ParseRDFExpression(std::string_view expr, const ROOT::Internal::RDF::RColumnRegister &colRegister,
                                    const ColumnNames_t &dataSourceColNames)
{
   // transform `#var` into `R_rdf_sizeof_var`
   TString preProcessedExpr(expr);
   // regex explanation:
   // #
   //     - matches the literal character #
   // (?!(ifdef|ifndef|if|else|elif|endif|pragma|define|undef|include|line))
   //     - negative lookahead (i.e. don't match these  occurrences) to exclude preprocessor directives e.g. #ifdef
   // ([a-zA-Z_][a-zA-Z0-9_]*)
   //     - match characters that make up the variable name after the #
   // (?=(?:[^"]*"[^"]*")*[^"]*$)
   //     - positive lookahead (i.e. match these occurrences) checking that there is always an even number of quotes
   //       *after* the matched character sequence, using the non-capturing group (?:[^"]*"[^"]*"). We leverage the
   //       fact that for any character sequence to be within quotes there must be an odd number of quotes after the
   //       sequence and before the end of the line.
   TPRegexp colSizeReplacer(
      R"REGEX(#(?!(ifdef|ifndef|if|else|elif|endif|pragma|define|undef|include|line))([a-zA-Z_][a-zA-Z0-9_]*)(?=(?:[^"]*"[^"]*")*[^"]*$))REGEX");
   colSizeReplacer.Substitute(preProcessedExpr, "R_rdf_sizeof_$2", "g");

   ColumnNames_t usedCols;
   ColumnNames_t usedAliases;
   std::tie(usedCols, usedAliases) =
      FindUsedColsAndAliases(std::string(preProcessedExpr), colRegister, dataSourceColNames);

   const auto exprNoAliases = ResolveAliases(preProcessedExpr, usedAliases, colRegister);

   // when we are done, exprWithVars willl be the same as preProcessedExpr but column names will be substituted with
   // the dummy variable names in varNames
   TString exprWithVars(exprNoAliases);

   ColumnNames_t varNames(usedCols.size());
   for (auto i = 0u; i < varNames.size(); ++i)
      varNames[i] = "var" + std::to_string(i);

   // sort the vector usedColsAndAliases by decreasing length of its elements,
   // so in case of friends we guarantee we never substitute a column name with another column containing it
   // ex. without sorting when passing "x" and "fr.x", the replacer would output "var0" and "fr.var0",
   // because it has already substituted "x", hence the "x" in "fr.x" would be recognized as "var0",
   // whereas the desired behaviour is handling them as "var0" and "var1"
   std::sort(usedCols.begin(), usedCols.end(),
             [](const std::string &a, const std::string &b) { return a.size() > b.size(); });
   for (const auto &col : usedCols) {
      const auto varIdx = std::distance(usedCols.begin(), std::find(usedCols.begin(), usedCols.end(), col));
      TPRegexp replacer("(?<!\\.)\\b" + EscapeDots(col) + "\\b");
      replacer.Substitute(exprWithVars, varNames[varIdx], "g");
   }

   return ParsedExpression{std::string(std::move(exprWithVars)), std::move(usedCols), std::move(varNames)};
}

/// The types that jitted wrapper functions take by const value rather than by reference
/// (see BuildFunctionString).
const std::vector<std::string> &FundamentalTypes()
{
   static const std::vector<std::string> fundamentalTypes = {
      "int",
      "signed",
      "signed int",
      "Int_t",
      "unsigned",
      "unsigned int",
      "UInt_t",
      "double",
      "Double_t",
      "float",
      "Float_t",
      "char",
      "Char_t",
      "unsigned char",
      "UChar_t",
      "bool",
      "Bool_t",
      "short",
      "short int",
      "Short_t",
      "long",
      "long int",
      "long long int",
      "Long64_t",
      "unsigned long",
      "unsigned long int",
      "ULong64_t",
      "std::size_t",
      "size_t",
      "Ssiz_t"
   };
   return fundamentalTypes;
}

/// Return the static global map of Filter/Define functions that have been jitted.
/// It's used to check whether a given expression has already been jitted, and
/// to look up its associated variable name if it is.
/// Keys in the map are the body of the expression, values are the name of the
/// jitted variable that corresponds to that expression. For example, for:
///     auto f1(){ return 42; }
/// key would be "(){ return 42; }" and value would be "f1".
std::unordered_map<std::string, std::string> &GetJittedExprs() {
   static std::unordered_map<std::string, std::string> jittedExpressions;
   return jittedExpressions;
}

std::string BuildFunctionString(const std::string &expr, const ColumnNames_t &vars, const ColumnNames_t &varTypes,
                                bool isSingleColumn = false, const std::string &varyColType = "")
{
   assert(vars.size() == varTypes.size());

   TPRegexp re(R"(\breturn\b)");
   const bool hasReturnStmt = re.MatchB(expr);

   const auto &fundamentalTypes = FundamentalTypes();

   std::stringstream ss;
   ss << "(";
   for (auto i = 0u; i < vars.size(); ++i) {
      std::string fullType;
      const auto &type = varTypes[i];
      if (std::find(fundamentalTypes.begin(), fundamentalTypes.end(), type) != fundamentalTypes.end()) {
         // pass it by const value to help detect common mistakes such as if(x = 3)
         fullType = "const " + type + " ";
      } else {
         // We pass by reference to avoid expensive copies
         // It can't be const reference in general, as users might want/need to call non-const methods on the values
         fullType = type + "& ";
      }
      ss << fullType << vars[i] << ", ";
   }
   if (!vars.empty())
      ss.seekp(-2, ss.cur);

   // When building the function expression for a Vary call, we try to help the
   // user by removing the need to explicitly write the vector return type.
   // For now, Vary works by returning a (nested) RVec, depending on how many
   // variables need to vary in lockstep.
   auto finalizeExprForVary = [&]() {
      std::string trailRetType{};
      // Trim formatting characters at the extremes of the user expression
      auto first_not_space = expr.find_first_not_of(" \n\t");
      auto last_not_space = expr.find_last_not_of(" \n\t");
      if (first_not_space != std::string::npos && last_not_space != std::string::npos && expr[first_not_space] == '{' &&
          expr[last_not_space] == '}') {
         // User expression is of type '{...}', a potential constructor for an
         // RVec. At the same time, they have not decided the RVec return type
         // Add trailing return type for the convenience of the user
         // The innermost value type is by default the type of the first given column
         trailRetType = " -> ";
         if (isSingleColumn)
            trailRetType += "ROOT::RVec<" + varyColType + ">";
         else
            trailRetType += "ROOT::RVec<ROOT::RVec<" + varyColType + ">>";
         trailRetType += ' ';
      }
      std::string trailRetToken{trailRetType.empty() ? ") {" : ')' + trailRetType + '{'};
      if (!hasReturnStmt)
         trailRetToken += " return ";
      return trailRetToken;
   };

   if (!varyColType.empty())
      ss << finalizeExprForVary();
   else
      ss << (hasReturnStmt ? ") {" : ") { return ");

   // Must inject \n to avoid cases where the user puts a comment after the expression
   ss << expr << "\n;}\n";

   return ss.str();
}

/// Declare a function to the interpreter in namespace R_rdf, return the name of the jitted function.
/// If the function is already in GetJittedExprs, return the name for the function that has already been jitted.
std::string DeclareFunction(const std::string &expr, const ColumnNames_t &vars, const ColumnNames_t &varTypes,
                            bool isSingleColumn = false, const std::string &varyColType = "")
{
   R__LOCKGUARD(gROOTMutex);

   auto t0 = std::chrono::high_resolution_clock::now();
   const auto funcCode = BuildFunctionString(expr, vars, varTypes, isSingleColumn, varyColType);
   auto t1 = std::chrono::high_resolution_clock::now();
   auto &exprMap = GetJittedExprs();
   const auto exprIt = exprMap.find(funcCode);
   if (exprIt != exprMap.end()) {
      // expression already there
      const auto funcName = exprIt->second;
      return funcName;
   }

   // new expression
   const auto funcBaseName = "func" + std::to_string(exprMap.size());
   const auto funcFullName = "R_rdf::" + funcBaseName;

   const auto toDeclare = "namespace R_rdf {\nauto " + funcBaseName + funcCode + "\nusing " + funcBaseName +
                          "_ret_t = typename ROOT::TypeTraits::CallableTraits<decltype(" + funcBaseName +
                          ")>::ret_type;\n}";
   ROOT::Internal::RDF::InterpreterDeclare(toDeclare);
   auto t2 = std::chrono::high_resolution_clock::now();
   double buildTime = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count() / 1000.0;
   double jitTime = std::chrono::duration_cast<std::chrono::microseconds>(t2 - t1).count() / 1000.0;
   R__LOG_DEBUG(10, ROOT::Detail::RDF::RDFLogChannel()) << "RDataFrame: Jit: build time " << buildTime << " ms, jitted time " << jitTime << " ms for " << funcBaseName << ":  \n" << funcCode << "\n";

   // InterpreterDeclare could throw. If it doesn't, mark the function as already jitted
   exprMap.insert({funcCode, funcFullName});

   return funcFullName;
}

/// Each jitted function comes with a func_ret_t type alias for its return type.
/// Resolve that alias and return the true type as string.
std::string RetTypeOfFunc(const std::string &funcName)
{
   const auto dt = gROOT->GetType((funcName + "_ret_t").c_str());
   R__ASSERT(dt != nullptr);
   const auto type = dt->GetFullTypeName();
   return type;
}

[[noreturn]] void
ThrowJitBuildActionHelperTypeError(const std::string &actionTypeNameBase, const std::type_info &helperArgType)
{
   int err = 0;
   const char *cname = TClassEdit::DemangleTypeIdName(helperArgType, err);
   std::string actionHelperTypeName = cname;
   delete[] cname;
   if (err != 0)
      actionHelperTypeName = helperArgType.name();

   std::string exceptionText =
      "RDataFrame::Jit: cannot just-in-time compile a \"" + actionTypeNameBase + "\" action using helper type \"" +
      actionHelperTypeName +
      "\". This typically happens in a custom `Fill` or `Book` invocation where the types of the input columns have "
      "not been specified as template parameters and the ROOT interpreter has no knowledge of this type of action "
      "helper. Please add template parameters for the types of the input columns to avoid jitting this action (i.e. "
      "`df.Fill<float>(..., {\"x\"})`, where `float` is the type of `x`) or declare the action helper type to the "
      "interpreter, e.g. via gInterpreter->Declare.";

   throw std::runtime_error(exceptionText);
}


////////////////////////////////////////////////////////////////////////////////
/// True if `name` can be the name of a C++ function called as `name(args...)`, i.e. a possibly
/// qualified name or template-id with no argument list or other expression syntax in it.
bool IsCppFunctionName(std::string_view name)
{
   if (name.empty())
      return false;
   // Reject anything that cannot be part of a qualified function name or template-id: the caller
   // probably passed a full expression rather than a function name.
   if (name.find_first_of("(){};\"'+-*/%=!|^&") != std::string_view::npos)
      return false;
   return std::isalpha(static_cast<unsigned char>(name[0])) || name[0] == '_' || name[0] == ':';
}

/// Strip cv-qualifiers, references and pointers from a type name, to compare spellings that
/// denote the same type, e.g. "const Float_t &" and "float".
std::string NormalizeTypeName(const std::string &name)
{
   std::string s;
   for (auto c : name) {
      if (c != ' ' && c != '&' && c != '*')
         s += c;
   }
   for (auto pos = s.find("const"); pos != std::string::npos; pos = s.find("const"))
      s.erase(pos, 5);
   return s;
}

bool IsFundamentalTypeName(const std::string &name)
{
   const auto &fundamentalTypes = FundamentalTypes();
   return std::find(fundamentalTypes.begin(), fundamentalTypes.end(), NormalizeTypeName(name)) !=
          fundamentalTypes.end();
}

/// The parameter spelling used for the wrapper lambda of a function-call Define: the column types
/// (call conversions happen inside the wrapper, exactly like the wrapper function that
/// BuildFunctionString generates for the equivalent jitted expression).
std::string WrapperParamDecl(const std::string &colType, const std::string &varName)
{
   return IsFundamentalTypeName(colType) ? "const " + colType + " " + varName : colType + " &" + varName;
}

/// How a function parameter type compares to the corresponding column type.
enum class ArgMatch { None, Convertible, Exact };

/// Calling a function that takes `paramType` with an argument of column type `colType` behaves like
/// the equivalent jitted expression if the types are the same (up to cv-qualifiers, references,
/// pointers and typedef spellings) or if a built-in conversion between fundamental types applies.
/// Any other implicit conversion might select a different overload than the jitted call would, so
/// those cases are left to the jitted expression path.
ArgMatch MatchArgToColumn(const std::string &paramType, const std::string &colType)
{
   if (NormalizeTypeName(paramType) == NormalizeTypeName(colType))
      return ArgMatch::Exact;
   try {
      if (ROOT::Internal::RDF::TypeName2TypeID(paramType) == ROOT::Internal::RDF::TypeName2TypeID(colType))
         return ArgMatch::Exact;
   } catch (const std::exception &) {
   }
   if (IsFundamentalTypeName(paramType) && IsFundamentalTypeName(colType))
      return ArgMatch::Convertible;
   return ArgMatch::None;
}

/// The pieces of information needed to book a Define that calls a known C++ function without
/// jitting a wrapper expression: return type, parameter types and address of the function.
struct RFuncCallInfo {
   std::string fRetTypeName;
   std::vector<std::string> fParamTypeNames;
   void *fAddress = nullptr;
};

/// Resolve `funcName` for a call with the given column types as arguments and, if it names an
/// unambiguous function whose address is available as a symbol, fill `info` and return true.
/// No code generation is involved: the lookup only uses interpreter metadata (abstract syntax
/// tree) and the dynamic symbol table. Successful lookups are cached (failures are not: the user
/// might declare new overloads later).
bool TryResolveFuncCall(const std::string &funcName, const ColumnNames_t &colTypes, RFuncCallInfo &info)
{
   std::string proto;
   for (auto i = 0u; i < colTypes.size(); ++i) {
      if (i > 0)
         proto += ',';
      proto += colTypes[i];
   }

   static std::unordered_map<std::string, RFuncCallInfo> sCache;
   static std::mutex sCacheMutex;
   const auto key = funcName + '\x01' + proto;
   {
      std::lock_guard<std::mutex> guard(sCacheMutex);
      if (auto it = sCache.find(key); it != sCache.end()) {
         info = it->second;
         return true;
      }
   }

   // The interpreter lookups happen outside sCacheMutex: they take their own locks internally and
   // can be slow the first time (e.g. autoloading). Concurrent lookups of the same function might
   // duplicate the work, which is harmless.
   //
   // Enumerate the overloads of the function and select the ones a call `funcName(colTypes...)`
   // would pick: exactly one argument per column (no default arguments), each matching the column
   // either exactly or via a built-in conversion. If the best candidates are not unique, the call is
   // ambiguous or otherwise not equivalent to the jitted expression: bail out and let the caller
   // fall back to jitting, which performs the real C++ overload resolution.
   TIter next(gROOT->GetListOfGlobalFunctions(/*load=*/true));
   const TFunction *best = nullptr;
   std::vector<std::string> bestParamTypes;
   int bestRank = 0; // 1 = some built-in conversion, 2 = all arguments match exactly
   int nBest = 0;
   while (auto *func = static_cast<TFunction *>(next())) {
      if (funcName != func->GetName())
         continue;
      auto *args = func->GetListOfMethodArgs();
      if (args->GetSize() != static_cast<int>(colTypes.size()) || func->GetNargsOpt() != 0) {
         // not a plain call with one argument per column: leave it to the jitted expression path
         continue;
      }
      std::vector<std::string> paramTypes;
      TIter nextArg(args);
      while (auto *arg = static_cast<TMethodArg *>(nextArg()))
         paramTypes.emplace_back(arg->GetFullTypeName());
      if (paramTypes.size() != colTypes.size())
         continue;

      int rank = 2;
      for (auto i = 0u; i < colTypes.size(); ++i) {
         const auto match = MatchArgToColumn(paramTypes[i], colTypes[i]);
         if (match == ArgMatch::None) {
            rank = 0;
            break;
         }
         if (match == ArgMatch::Convertible)
            rank = 1;
      }
      if (rank == 0)
         continue;
      if (rank > bestRank) {
         bestRank = rank;
         best = func;
         bestParamTypes = std::move(paramTypes);
         nBest = 1;
      } else if (rank == bestRank) {
         ++nBest;
      }
   }

   if (bestRank == 0 || nBest != 1)
      return false;

   RFuncCallInfo result;
   result.fRetTypeName = best->GetReturnTypeName();
   // Types that would make the jitted wrapper or the column value invalid are left to the
   // jitted expression path (which fails with its usual, more informative error messages).
   if (result.fRetTypeName.find('&') != std::string::npos || result.fRetTypeName.find('*') != std::string::npos ||
       NormalizeTypeName(result.fRetTypeName) == "void" ||
       NormalizeTypeName(result.fRetTypeName).find("auto") != std::string::npos)
      return false;
   result.fParamTypeNames = std::move(bestParamTypes);

   const char *mangledName = best->GetMangledName();
   result.fAddress = mangledName ? gInterpreter->FindSym(mangledName) : nullptr;
   if (!result.fAddress)
      return false;

   R__LOG_DEBUG(10, ROOT::Detail::RDF::RDFLogChannel())
      << "RDataFrame: Define \"" << funcName << "\" resolved to a compiled function (" << result.fRetTypeName
      << "(*)(" << proto << ")) at " << ROOT::Internal::RDF::PrettyPrintAddr(result.fAddress);
   {
      std::lock_guard<std::mutex> guard(sCacheMutex);
      sCache.emplace(key, result);
   }
   info = result;
   return true;
}

/// The jitted wrapper lambda that calls the function at `info.fAddress` with the column values as
/// arguments: same parameter spellings and call conversions as the wrapper function that
/// BuildFunctionString generates for the equivalent jitted expression. `fnPtrType` is set to the
/// matching function-pointer type, to cast the runtime address back to a callable.
std::string FuncWrapperLambda(const RFuncCallInfo &info, const ColumnNames_t &colTypes, std::string &fnPtrType)
{
   std::string lambdaParams, callArgs, fnPtrParams;
   for (auto i = 0u; i < colTypes.size(); ++i) {
      if (i > 0) {
         lambdaParams += ", ";
         callArgs += ", ";
         fnPtrParams += ", ";
      }
      lambdaParams += WrapperParamDecl(colTypes[i], "var" + std::to_string(i));
      callArgs += "var" + std::to_string(i);
      fnPtrParams += info.fParamTypeNames[i];
   }
   fnPtrType = info.fRetTypeName + "(*)(" + fnPtrParams + ")";
   return "[fn](" + lambdaParams + ") -> " + info.fRetTypeName + " { return fn(" + callArgs + "); }";
}

/// The expression `funcName(col0, col1, ...)`, i.e. the jitted equivalent of the funcName overloads.
std::string MakeFuncCallExpression(std::string_view funcName, const ColumnNames_t &colNames)
{
   std::string expression(funcName);
   expression += '(';
   for (auto i = 0u; i < colNames.size(); ++i) {
      if (i > 0)
         expression += ", ";
      expression += colNames[i];
   }
   expression += ')';
   return expression;
}

bool IsBoolTypeName(const std::string &name)
{
   const auto normalized = NormalizeTypeName(name);
   return normalized == "bool" || normalized == "Bool_t";
}

bool IsRVecTypeName(const std::string &name)
{
   const auto normalized = NormalizeTypeName(name);
   return normalized.rfind("RVec<", 0) == 0 || normalized.rfind("ROOT::RVec<", 0) == 0 ||
          normalized.rfind("ROOT::VecOps::RVec<", 0) == 0;
}

} // anonymous namespace

namespace ROOT {
namespace Internal {
namespace RDF {

/// Take a list of column names, return that list with entries starting by '#' filtered out.
/// The function throws when filtering out a column this way.
ColumnNames_t FilterArraySizeColNames(const ColumnNames_t &columnNames, const std::string &action)
{
   ColumnNames_t columnListWithoutSizeColumns;
   ColumnNames_t filteredColumns;
   std::copy_if(columnNames.begin(), columnNames.end(), std::back_inserter(columnListWithoutSizeColumns),
                [&](const std::string &name) {
                   if (name[0] == '#') {
                     filteredColumns.emplace_back(name);
                      return false;
                   } else {
                      return true;
                   }
                });

   if (!filteredColumns.empty()) {
      std::string msg = "Column name(s) {";
      for (auto &c : filteredColumns)
         msg += c + ", ";
      msg[msg.size() - 2] = '}';
      msg += "will be ignored. Please go through a valid Alias to " + action + " an array size column";
      throw std::runtime_error(msg);
   }

   return columnListWithoutSizeColumns;
}

void CheckValidCppVarName(std::string_view var, const std::string &where)
{
   bool isValid = true;

   if (var.empty())
      isValid = false;
   const char firstChar = var[0];

   // first character must be either a letter or an underscore
   auto isALetter = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); };
   const bool isValidFirstChar = firstChar == '_' || isALetter(firstChar);
   if (!isValidFirstChar)
      isValid = false;

   // all characters must be either a letter, an underscore or a number
   auto isANumber = [](char c) { return c >= '0' && c <= '9'; };
   auto isValidTok = [&isALetter, &isANumber](char c) { return c == '_' || isALetter(c) || isANumber(c); };
   for (const char c : var)
      if (!isValidTok(c))
         isValid = false;

   if (!isValid) {
      const auto objName = where == "Define" ? "column" : (where == "Alias" ? "alias" : "variation");
      const auto error = "RDataFrame::" + where + ": cannot define " + objName + " \"" + std::string(var) +
                         "\". Not a valid C++ variable name.";
      throw std::runtime_error(error);
   }
}

std::string DemangleTypeIdName(const std::type_info &typeInfo)
{
   int dummy(0);
   char *tn = TClassEdit::DemangleTypeIdName(typeInfo, dummy);
   std::string tname(tn);
   free(tn);
   return tname;
}

ColumnNames_t
ConvertRegexToColumns(const ColumnNames_t &colNames, std::string_view columnNameRegexp, std::string_view callerName)
{
   const auto theRegexSize = columnNameRegexp.size();
   std::string theRegex(columnNameRegexp);

   const auto isEmptyRegex = 0 == theRegexSize;
   // This is to avoid cases where branches called b1, b2, b3 are all matched by expression "b"
   if (theRegexSize > 0 && theRegex[0] != '^')
      theRegex = "^" + theRegex;
   if (theRegexSize > 0 && theRegex[theRegexSize - 1] != '$')
      theRegex = theRegex + "$";

   ColumnNames_t selectedColumns;

   // Since we support gcc48 and it does not provide in its stl std::regex,
   // we need to use TPRegexp
   TPRegexp regexp(theRegex);
   for (auto &&colName : colNames) {
      if ((isEmptyRegex || regexp.MatchB(colName.c_str())) && !IsInternalColumn(colName)) {
         selectedColumns.emplace_back(colName);
      }
   }

   if (selectedColumns.empty()) {
      std::string text(callerName);
      if (columnNameRegexp.empty()) {
         text = ": there is no column available to match.";
      } else {
         text = ": regex \"" + std::string(columnNameRegexp) + "\" did not match any column.";
      }
      throw std::runtime_error(text);
   }
   return selectedColumns;
}

/// Throw if column `definedColView` is already there.
void CheckForRedefinition(const std::string &where, std::string_view definedColView, const RColumnRegister &colRegister,
                          const ColumnNames_t &dataSourceColumns)
{

   std::string error{};
   if (colRegister.IsAlias(definedColView))
      error = "An alias with that name, pointing to column \"" + std::string(colRegister.ResolveAlias(definedColView)) +
              "\", already exists in this branch of the computation graph.";
   else if (colRegister.IsDefineOrAlias(definedColView))
      error = "A column with that name has already been Define'd. Use Redefine to force redefinition.";
   else if (std::find(dataSourceColumns.begin(), dataSourceColumns.end(), definedColView) != dataSourceColumns.end())
      error =
         "A column with that name is already present in the input data source. Use Redefine to force redefinition.";

   if (!error.empty()) {
      error = "RDataFrame::" + where + ": cannot define column \"" + std::string(definedColView) + "\". " + error;
      throw std::runtime_error(error);
   }
}

/// Throw if column `definedColView` is _not_ already there.
///
/// Aliases can be Redefined and Varied: from the node returned by those operations on, the alias name behaves like
/// a Define of the same name (the alias entry is shadowed / dropped). Only DefaultValueFor rejects them: it only
/// makes sense for original columns of the input data source.
void CheckForDefinition(const std::string &where, std::string_view definedColView, const RColumnRegister &colRegister,
                        const ColumnNames_t &dataSourceColumns)
{
   std::string error{};

   // Redefine/Vary of an alias shadow the alias from that node on, but the internal aliases (tdfentry_, tdfslot_)
   // are bookkeeping of the computation graph and must keep pointing to their columns.
   if (colRegister.IsAlias(definedColView) && IsInternalColumn(definedColView))
      error = "This is an internal column of the computation graph and cannot be Redefined or Varied.";

   const bool isAlreadyDefined = colRegister.IsDefineOrAlias(definedColView);
   const bool isADSColumn =
      std::find(dataSourceColumns.begin(), dataSourceColumns.end(), definedColView) != dataSourceColumns.end();

   if (!isAlreadyDefined && !isADSColumn)
      error = "No column with that name was found in the dataset. Use Define to create a new column.";

   if (!error.empty()) {
      if (where == "DefaultValueFor")
         error = "RDataFrame::" + where + ": cannot provide default values for column \"" +
                 std::string(definedColView) + "\". " + error;
      else
         error = "RDataFrame::" + where + ": cannot redefine or vary column \"" + std::string(definedColView) + "\". " +
                 error;
      throw std::runtime_error(error);
   }
}

/// Throw if the column has systematic variations attached.
void CheckForNoVariations(const std::string &where, std::string_view definedColView, const RColumnRegister &colRegister)
{
   const std::string definedCol(definedColView);
   const auto &variationDeps = colRegister.GetVariationDeps(definedCol);
   if (!variationDeps.empty()) {
      if (where == "Redefine") {
         const std::string error = "RDataFrame::" + where + ": cannot redefine column \"" + definedCol +
                                   "\". The column depends on one or more systematic variations and re-defining varied "
                                   "columns is not supported.";
         throw std::runtime_error(error);
      } else if (where == "DefaultValueFor") {
         const std::string error = "RDataFrame::" + where + ": cannot provide a default value for column \"" +
                                   definedCol +
                                   "\". The column depends on one or more systematic variations and it should not be "
                                   "possible to have missing values in varied columns.";
         throw std::runtime_error(error);
      } else {
         const std::string error =
            "RDataFrame::" + where + ": this operation cannot work with columns that depend on systematic variations.";
         throw std::runtime_error(error);
      }
   }
}

void CheckTypesAndPars(unsigned int nTemplateParams, unsigned int nColumnNames)
{
   if (nTemplateParams != nColumnNames) {
      std::string err_msg = "The number of template parameters specified is ";
      err_msg += std::to_string(nTemplateParams);
      err_msg += " while ";
      err_msg += std::to_string(nColumnNames);
      err_msg += " columns have been specified.";
      throw std::runtime_error(err_msg);
   }
}

/// Choose between local column names or default column names, throw in case of errors.
const ColumnNames_t
SelectColumns(unsigned int nRequiredNames, const ColumnNames_t &names, const ColumnNames_t &defaultNames)
{
   if (names.empty()) {
      // use default column names
      if (defaultNames.size() < nRequiredNames)
         throw std::runtime_error(
            std::to_string(nRequiredNames) + " column name" + (nRequiredNames == 1 ? " is" : "s are") +
            " required but none were provided and the default list has size " + std::to_string(defaultNames.size()));
      // return first nRequiredNames default column names
      return ColumnNames_t(defaultNames.begin(), defaultNames.begin() + nRequiredNames);
   } else {
      // use column names provided by the user to this particular transformation/action
      if (names.size() != nRequiredNames) {
         auto msg = std::to_string(nRequiredNames) + " column name" + (nRequiredNames == 1 ? " is" : "s are") +
                    " required but " + std::to_string(names.size()) + (names.size() == 1 ? " was" : " were") +
                    " provided:";
         for (const auto &name : names)
            msg += " \"" + name + "\",";
         msg.back() = '.';
         throw std::runtime_error(msg);
      }
      return names;
   }
}

ColumnNames_t FindUnknownColumns(const ColumnNames_t &requiredCols, const RColumnRegister &definedCols,
                                 const ColumnNames_t &dataSourceColumns)
{
   ColumnNames_t unknownColumns;
   for (auto &column : requiredCols) {
      if (definedCols.IsDefineOrAlias(column))
         continue;
      const auto isDataSourceColumn =
         std::find(dataSourceColumns.begin(), dataSourceColumns.end(), column) != dataSourceColumns.end();
      if (isDataSourceColumn)
         continue;
      unknownColumns.emplace_back(column);
   }
   return unknownColumns;
}

std::vector<std::string> GetFilterNames(const std::shared_ptr<RLoopManager> &loopManager)
{
   return loopManager->GetFiltersNames();
}

ParsedTreePath ParseTreePath(std::string_view fullTreeName)
{
   // split name into directory and treename if needed
   std::string_view dirName = "";
   std::string_view treeName = fullTreeName;
   const auto lastSlash = fullTreeName.rfind('/');
   if (std::string_view::npos != lastSlash) {
      dirName = treeName.substr(0, lastSlash);
      treeName = treeName.substr(lastSlash + 1, treeName.size());
   }
   return {std::string(treeName), std::string(dirName)};
}

std::string PrettyPrintAddr(const void *const addr)
{
   std::stringstream s;
   // Windows-friendly
   s << std::hex << std::showbase << reinterpret_cast<size_t>(addr);
   return s.str();
}

/// Book the jitting of a Filter call
std::shared_ptr<RDFDetail::RJittedFilter>
BookFilterJit(std::shared_ptr<RDFDetail::RNodeBase> prevNode, std::string_view name, std::string_view expression,
              const RColumnRegister &colRegister, TTree *tree, RDataSource *ds)
{
   const auto &dsColumns = ds ? ds->GetColumnNames() : ColumnNames_t{};

   const auto parsedExpr = ParseRDFExpression(expression, colRegister, dsColumns);
   const auto exprVarTypes =
      GetValidatedArgTypes(parsedExpr.fUsedCols, colRegister, tree, ds, "Filter", /*vector2RVec=*/true);
   const auto funcName = DeclareFunction(parsedExpr.fExpr, parsedExpr.fVarNames, exprVarTypes);
   const auto type = RetTypeOfFunc(funcName);
   if (type != "bool")
      throw std::runtime_error("Filter: the following expression does not evaluate to bool:\n" +
                               std::string(expression));

   auto *lm = prevNode->GetLoopManagerUnchecked();
   const auto jittedFilter = std::make_shared<RDFDetail::RJittedFilter>(
      lm, name, Union(colRegister.GetVariationDeps(parsedExpr.fUsedCols), prevNode->GetVariations()), prevNode);

   // Produce code snippet that creates the filter and registers it with the corresponding RJittedFilter
   std::stringstream filterInvocation;
   filterInvocation << "(const std::vector<std::string> &colNames, "
                    << "ROOT::Internal::RDF::RColumnRegister &colRegister, "
                    << "ROOT::Detail::RDF::RLoopManager &lm, "
                    << "void *jittedFilter, "
                    << "std::shared_ptr<void> *) {\n";
   filterInvocation << "   ROOT::Internal::RDF::JitFilterHelper(" << funcName << ", "
                    << "colNames, "
                    << "colRegister, "
                    << "lm, "
                    << "reinterpret_cast<ROOT::Detail::RDF::RJittedFilter*>(jittedFilter)"
                    << ");\n}\n";
   lm->RegisterJitHelperCall(filterInvocation.str(),
                             std::make_unique<ROOT::Internal::RDF::RColumnRegister>(colRegister), parsedExpr.fUsedCols,
                             jittedFilter);

   return jittedFilter;
}

/// Book the jitting of a Define call
std::shared_ptr<RJittedDefine> BookDefineJit(std::string_view name, std::string_view expression, RLoopManager &lm,
                                             RDataSource *ds, const RColumnRegister &colRegister)
{
   const auto &dsColumns = ds ? ds->GetColumnNames() : ColumnNames_t{};

   const auto parsedExpr = ParseRDFExpression(expression, colRegister, dsColumns);
   const auto exprVarTypes =
      GetValidatedArgTypes(parsedExpr.fUsedCols, colRegister, nullptr, ds, "Define", /*vector2RVec=*/true);
   const auto funcName = DeclareFunction(parsedExpr.fExpr, parsedExpr.fVarNames, exprVarTypes);
   const auto type = RetTypeOfFunc(funcName);

   auto jittedDefine = std::make_shared<RDFDetail::RJittedDefine>(name, type, lm, colRegister, parsedExpr.fUsedCols);

   // lifetime of pointees:
   // - lm is the loop manager, and if that goes out of scope jitting does not happen at all (i.e. will always be valid)
   // - jittedDefine: heap-allocated weak_ptr that will be deleted by JitDefineHelper after usage
   // - definesAddr: heap-allocated, will be deleted by JitDefineHelper after usage
   std::stringstream defineInvocation;
   defineInvocation << "(const std::vector<std::string> &colNames, "
                    << "ROOT::Internal::RDF::RColumnRegister &colRegister, "
                    << "ROOT::Detail::RDF::RLoopManager &lm, "
                    << "void *jittedDefine, "
                    << "std::shared_ptr<void> *) {\n";
   defineInvocation << "   ROOT::Internal::RDF::JitDefineHelper<ROOT::Internal::RDF::DefineTypes::RDefineTag>("
                    << funcName << ", "
                    << "colNames, "
                    << "colRegister, "
                    << "lm, "
                    << "reinterpret_cast<ROOT::Detail::RDF::RJittedDefine *>(jittedDefine)"
                    << ");\n}\n";
   lm.RegisterJitHelperCall(defineInvocation.str(), std::make_unique<ROOT::Internal::RDF::RColumnRegister>(colRegister),
                            parsedExpr.fUsedCols, jittedDefine);

   return jittedDefine;
}

/// Book a Define whose expression is a call to a named C++ function with the given columns as
/// arguments, i.e. the equivalent of BookDefineJit on the expression `funcName(col0, col1, ...)`.
/// If the function can be resolved from interpreter metadata without code generation, the call is
/// booked with a jitted registrator that is shared by all functions with the same signature (the
/// function address is passed as runtime data) and no wrapper function is jitted.
/// Otherwise this falls back to BookDefineJit on the equivalent string expression, so the
/// semantics are always those of the jitted expression path.
std::shared_ptr<RJittedDefine> BookDefineFunc(std::string_view name, std::string_view funcName,
                                              const ColumnNames_t &columns, RLoopManager &lm, RDataSource *ds,
                                              const RColumnRegister &colRegister)
{
   if (!IsCppFunctionName(funcName)) {
      throw std::runtime_error("RDataFrame: \"" + std::string(funcName) +
                               "\" is not a valid C++ function name. The funcName overloads of Define/Redefine take "
                               "the name of a function that is called with the given columns as arguments; to use a "
                               "C++ expression instead, call Define(name, expression) or Redefine(name, expression).");
   }

   const auto colNames = GetValidatedColumnNames(lm, columns.size(), columns, colRegister, ds);
   const auto colTypes = GetValidatedArgTypes(colNames, colRegister, nullptr, ds, "Define", /*vector2RVec=*/true);

   RFuncCallInfo info;
   if (TryResolveFuncCall(std::string(funcName), colTypes, info)) {
      std::string fnPtrType;
      const auto lambda = FuncWrapperLambda(info, colTypes, fnPtrType);

      // The body below only depends on the function signature (the address travels in helperArg),
      // so RegisterJitHelperCall shares one jitted registrator across all functions with the same
      // (return type, parameter types, column types).
      std::string funcInvocation =
         "(const std::vector<std::string> &colNames, ROOT::Internal::RDF::RColumnRegister &colRegister, "
         "ROOT::Detail::RDF::RLoopManager &lm, void *jittedDefine, std::shared_ptr<void> *helperArg) {\n"
         "   auto fn = reinterpret_cast<" + fnPtrType + ">((*helperArg).get());\n"
         "   ROOT::Internal::RDF::JitDefineHelper<ROOT::Internal::RDF::DefineTypes::RDefineTag>(\n"
         "      " + lambda + ",\n"
         "      colNames, colRegister, lm, reinterpret_cast<ROOT::Detail::RDF::RJittedDefine *>(jittedDefine));\n}\n";

      auto jittedDefine =
         std::make_shared<RDFDetail::RJittedDefine>(name, info.fRetTypeName, lm, colRegister, colNames);
      // lifetime of pointees as in BookDefineJit; the function address in `argument` is not owned
      lm.RegisterJitHelperCall(funcInvocation, std::make_unique<RColumnRegister>(colRegister), colNames, jittedDefine,
                               std::shared_ptr<void>(info.fAddress, [](void *) {}));
      return jittedDefine;
   }

   // Fallback: book the equivalent string expression on the regular jitted path, e.g. Define("z",
   // "func(a, b)") for Define("z", "func", {"a", "b"}): identical semantics and error messages.
   return BookDefineJit(name, MakeFuncCallExpression(funcName, colNames), lm, ds, colRegister);
}


namespace {
/// Same logic as RInterfaceBase::GetColumnType, for use from the out-of-line booking helpers.
std::string GetColumnTypeForBooking(const RColumnRegister &colRegister, RDataSource *ds, std::string_view column)
{
   const auto col = colRegister.ResolveAliasFully(column);
   RDFDetail::RDefineBase *define = colRegister.GetDefine(col);
   return ColumnName2ColumnTypeName(std::string(col), nullptr, ds, define, /*vector2RVec=*/true);
}

/// Book a compiled Define (no jitting) with the same bookkeeping as RInterface::DefineImpl.
template <typename F>
RColumnRegister BookTypedDefine(std::string_view name, F expression, const ColumnNames_t &columns,
                                RColumnRegister &colRegister, RLoopManager &lm, RDataSource *ds)
{
   using ArgTypes_t = typename ROOT::TypeTraits::CallableTraits<F>::arg_types;
   using RetType = typename ROOT::TypeTraits::CallableTraits<F>::ret_type;
   constexpr auto nColumns = ArgTypes_t::list_size;

   const auto validColumnNames = GetValidatedColumnNames(lm, nColumns, columns, colRegister, ds);
   if (ds)
      AddDSColumns(validColumnNames, lm, *ds, ArgTypes_t{}, colRegister);

   auto retTypeName = TypeID2TypeName(typeid(RetType));
   if (retTypeName.empty())
      retTypeName = "CLING_UNKNOWN_TYPE_" + DemangleTypeIdName(typeid(RetType));

   using NewCol_t = ROOT::Detail::RDF::RDefine<F, ROOT::Detail::RDF::ExtraArgsForDefine::None>;
   auto newColumn = std::make_shared<NewCol_t>(name, retTypeName, std::move(expression), validColumnNames,
                                               colRegister, lm);
   RColumnRegister newCols(colRegister);
   newCols.AddDefine(std::move(newColumn));
   return newCols;
}

/// Book a copy Define/Redefine if `expression` is just the name of a column of a simple type.
std::optional<RColumnRegister> BookCopyDefineIfPossible(std::string_view name, std::string_view expression,
                                                        RColumnRegister &colRegister, RLoopManager &lm,
                                                        RDataSource *ds)
{
   auto isNameChar = [](char c, bool first) {
      return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '#' ||
             (!first && ((c >= '0' && c <= '9') || c == '.'));
   };
   const auto begin = expression.find_first_not_of(" \t\n\r");
   if (begin == std::string_view::npos)
      return std::nullopt;
   const std::string_view trimmed = expression.substr(begin, expression.find_last_not_of(" \t\n\r") - begin + 1);
   for (auto i = 0u; i < trimmed.size(); ++i)
      if (!isNameChar(trimmed[i], i == 0) || (trimmed[i] == '.' && (i == 0 || i + 1 == trimmed.size())))
         return std::nullopt;
   const std::string srcCol(trimmed);

   std::string srcTypeName;
   try {
      srcTypeName = GetColumnTypeForBooking(colRegister, ds, srcCol);
      if (TypeID2TypeName(TypeName2TypeID(srcTypeName)) != srcTypeName)
         return std::nullopt;
   } catch (const std::exception &) {
      return std::nullopt;
   }

   auto book = [&](auto xTag) -> std::optional<RColumnRegister> {
      using X = typename decltype(xTag)::type;
      auto copy = [](const X &v) -> X { return v; };
      return BookTypedDefine(name, copy, ColumnNames_t{srcCol}, colRegister, lm, ds);
   };

   const auto &srcId = TypeName2TypeID(srcTypeName);
   if (srcId == typeid(bool))
      return book(RTypeTag<bool>{});
   if (srcId == typeid(int))
      return book(RTypeTag<int>{});
   if (srcId == typeid(unsigned int))
      return book(RTypeTag<unsigned int>{});
   if (srcId == typeid(Long64_t))
      return book(RTypeTag<Long64_t>{});
   if (srcId == typeid(ULong64_t))
      return book(RTypeTag<ULong64_t>{});
   if (srcId == typeid(float))
      return book(RTypeTag<float>{});
   if (srcId == typeid(double))
      return book(RTypeTag<double>{});
   if (srcId == typeid(ROOT::VecOps::RVec<bool>))
      return book(RTypeTag<ROOT::VecOps::RVec<bool>>{});
   if (srcId == typeid(ROOT::VecOps::RVec<int>))
      return book(RTypeTag<ROOT::VecOps::RVec<int>>{});
   if (srcId == typeid(ROOT::VecOps::RVec<float>))
      return book(RTypeTag<ROOT::VecOps::RVec<float>>{});
   if (srcId == typeid(ROOT::VecOps::RVec<double>))
      return book(RTypeTag<ROOT::VecOps::RVec<double>>{});
   return std::nullopt;
}
} // namespace

RColumnRegister BookDefineString(std::string_view name, std::string_view expression, RColumnRegister &colRegister,
                                 RLoopManager &lm, RDataSource *ds)
{
   constexpr auto where = "Define";
   CheckValidCppVarName(name, where);
   CheckForRedefinition(where, name, colRegister, ds ? ds->GetColumnNames() : ColumnNames_t{});

   if (const auto literal = ParseNumericLiteral(expression)) {
      if (literal->isInt) {
         if (literal->i >= std::numeric_limits<int>::min() && literal->i <= std::numeric_limits<int>::max()) {
            const int value = static_cast<int>(literal->i);
            return BookTypedDefine(name, [value]() -> int { return value; }, {}, colRegister, lm, ds);
         }
      } else {
         const double value = literal->d;
         return BookTypedDefine(name, [value]() -> double { return value; }, {}, colRegister, lm, ds);
      }
   }

   if (const auto access = ParseRVecAccess(expression)) {
      const std::type_info *vecId = nullptr, *idxId = nullptr;
      try {
         vecId = &TypeName2TypeID(GetColumnTypeForBooking(colRegister, ds, access->vecCol));
         if (!access->idxIsLiteral)
            idxId = &TypeName2TypeID(GetColumnTypeForBooking(colRegister, ds, access->idx));
      } catch (const std::exception &) {
         // fall back to jitting
      }
      auto bookTyped = [&](auto xTag) -> std::optional<RColumnRegister> {
         using X = typename decltype(xTag)::type;
         if (access->idxIsLiteral) {
            if (access->idxValue < std::numeric_limits<int>::min() ||
                access->idxValue > std::numeric_limits<int>::max())
               return std::nullopt;
            const int idx = static_cast<int>(access->idxValue);
            auto fn = [idx](const ROOT::VecOps::RVec<X> &v) -> X { return v[idx]; };
            return BookTypedDefine(name, fn, {access->vecCol}, colRegister, lm, ds);
         }
         if (idxId != nullptr && *idxId == typeid(int)) {
            auto fn = [](const ROOT::VecOps::RVec<X> &v, const int &i) -> X { return v[i]; };
            return BookTypedDefine(name, fn, {access->vecCol, access->idx}, colRegister, lm, ds);
         }
         if (idxId != nullptr && *idxId == typeid(ROOT::VecOps::RVec<int>)) {
            auto fn = [](const ROOT::VecOps::RVec<X> &v, const ROOT::VecOps::RVec<int> &m) -> ROOT::VecOps::RVec<X> {
               return v[m];
            };
            return BookTypedDefine(name, fn, {access->vecCol, access->idx}, colRegister, lm, ds);
         }
         return std::nullopt;
      };
      std::optional<RColumnRegister> typed;
      if (vecId != nullptr && *vecId == typeid(ROOT::VecOps::RVec<float>))
         typed = bookTyped(RTypeTag<float>{});
      else if (vecId != nullptr && *vecId == typeid(ROOT::VecOps::RVec<double>))
         typed = bookTyped(RTypeTag<double>{});
      else if (vecId != nullptr && *vecId == typeid(ROOT::VecOps::RVec<int>))
         typed = bookTyped(RTypeTag<int>{});
      if (typed.has_value())
         return *typed;
   }

   if (auto copyDefine = BookCopyDefineIfPossible(name, expression, colRegister, lm, ds))
      return *copyDefine;

   auto jittedDefine = BookDefineJit(name, expression, lm, ds, colRegister);
   RColumnRegister newCols(colRegister);
   newCols.AddDefine(std::move(jittedDefine));
   return newCols;
}

RColumnRegister BookRedefineString(std::string_view name, std::string_view expression, RColumnRegister &colRegister,
                                   RLoopManager &lm, RDataSource *ds)
{
   constexpr auto where = "Redefine";
   CheckValidCppVarName(name, where);
   CheckForDefinition(where, name, colRegister, ds ? ds->GetColumnNames() : ColumnNames_t{});
   CheckForNoVariations(where, name, colRegister);

   if (auto copyDefine = BookCopyDefineIfPossible(name, expression, colRegister, lm, ds))
      return *copyDefine;

   auto jittedDefine = BookDefineJit(name, expression, lm, ds, colRegister);
   RColumnRegister newCols(colRegister);
   newCols.AddDefine(std::move(jittedDefine));
   return newCols;
}

/// Book a Redefine whose expression is a call to the named C++ function with the given columns as
/// arguments: the same as BookDefineFunc for Define(name, funcName, columns), with the Redefine
/// name checks and the same fallback to jitting `funcName(columns...)`.
RColumnRegister BookRedefineFuncString(std::string_view name, std::string_view funcName, const ColumnNames_t &columns,
                                       RColumnRegister &colRegister, RLoopManager &lm, RDataSource *ds)
{
   constexpr auto where = "Redefine";
   CheckValidCppVarName(name, where);
   CheckForDefinition(where, name, colRegister, ds ? ds->GetColumnNames() : ColumnNames_t{});
   CheckForNoVariations(where, name, colRegister);

   auto jittedDefine = BookDefineFunc(name, funcName, columns, lm, ds, colRegister);
   RColumnRegister newCols(colRegister);
   newCols.AddDefine(std::move(jittedDefine));
   return newCols;
}

RColumnRegister BookDefineFuncString(std::string_view name, std::string_view funcName,
                                     const ColumnNames_t &columns, RColumnRegister &colRegister, RLoopManager &lm,
                                     RDataSource *ds)
{
   constexpr auto where = "Define";
   CheckValidCppVarName(name, where);
   CheckForRedefinition(where, name, colRegister, ds ? ds->GetColumnNames() : ColumnNames_t{});
   auto jittedDefine = BookDefineFunc(name, funcName, columns, lm, ds, colRegister);
   RColumnRegister newCols(colRegister);
   newCols.AddDefine(std::move(jittedDefine));
   return newCols;
}

/// Book the jitting of a DefinePerSample call
std::shared_ptr<RJittedDefine> BookDefinePerSampleJit(std::string_view name, std::string_view expression,
                                                      RLoopManager &lm, const RColumnRegister &colRegister)
{
   const auto funcName = DeclareFunction(std::string(expression), {"rdfslot_", "rdfsampleinfo_"},
                                         {"unsigned int", "const ROOT::RDF::RSampleInfo"});
   const auto retType = RetTypeOfFunc(funcName);

   auto jittedDefine = std::make_shared<RDFDetail::RJittedDefine>(name, retType, lm, colRegister, ColumnNames_t{});

   // lifetime of pointees:
   // - lm is the loop manager, and if that goes out of scope jitting does not happen at all (i.e. will always be valid)
   // - jittedDefine: heap-allocated weak_ptr that will be deleted by JitDefineHelper after usage
   // - definesAddr: heap-allocated, will be deleted by JitDefineHelper after usage
   std::stringstream defineInvocation;
   defineInvocation << "(const std::vector<std::string> &colNames, "
                    << "ROOT::Internal::RDF::RColumnRegister &colRegister, "
                    << "ROOT::Detail::RDF::RLoopManager &lm, "
                    << "void *jittedDefine, "
                    << "std::shared_ptr<void> *) {\n";
   defineInvocation << "   ROOT::Internal::RDF::JitDefineHelper<ROOT::Internal::RDF::DefineTypes::RDefinePerSampleTag>("
                    << funcName << ", "
                    << "colNames, "
                    << "colRegister, "
                    << "lm, "
                    << "reinterpret_cast<ROOT::Detail::RDF::RJittedDefine *>(jittedDefine)"
                    << ");\n}\n";
   lm.RegisterJitHelperCall(defineInvocation.str(), std::make_unique<ROOT::Internal::RDF::RColumnRegister>(colRegister),
                            {}, jittedDefine);
   return jittedDefine;
}

/// Book the jitting of a Vary call
std::shared_ptr<RJittedVariation>
BookVariationJit(const std::vector<std::string> &colNames, std::string_view variationName,
                 const std::vector<std::string> &variationTags, std::string_view expression, RLoopManager &lm,
                 RDataSource *ds, const RColumnRegister &colRegister, bool isSingleColumn,
                 const std::string &varyColType)
{
   const auto &dsColumns = ds ? ds->GetColumnNames() : ColumnNames_t{};

   const auto parsedExpr = ParseRDFExpression(expression, colRegister, dsColumns);
   const auto exprVarTypes =
      GetValidatedArgTypes(parsedExpr.fUsedCols, colRegister, nullptr, ds, "Vary", /*vector2RVec=*/true);
   const auto funcName =
      DeclareFunction(parsedExpr.fExpr, parsedExpr.fVarNames, exprVarTypes, isSingleColumn, varyColType);
   const auto type = RetTypeOfFunc(funcName);

   if (type.rfind("ROOT::VecOps::RVec", 0) != 0) {
      throw std::runtime_error(
         "Jitted Vary expressions must return an RVec object. The following expression return type is '" + type +
         "' instead:\n" + parsedExpr.fExpr);
   }

   auto jittedVariation = std::make_shared<RJittedVariation>(colNames, variationName, variationTags, type, colRegister,
                                                             lm, parsedExpr.fUsedCols);

   // build invocation to JitVariationHelper
   // variation tag (array of strings) passed as const char** plus size.
   // lifetime of pointees:
   // - lm is the loop manager, and if that goes out of scope jitting does not happen at all (i.e. will always be valid)
   // - jittedVariation: heap-allocated weak_ptr that will be deleted by JitDefineHelper after usage
   // - definesAddr: heap-allocated, will be deleted by JitDefineHelper after usage
   // - variedColsOnHeap: deleted by registration function
   std::stringstream varyInvocation;
   varyInvocation << "(const std::vector<std::string> &inputColNames, "
                  << "ROOT::Internal::RDF::RColumnRegister &colRegister, "
                  << "ROOT::Detail::RDF::RLoopManager &lm, "
                  << "void *jittedVariation, "
                  << "std::shared_ptr<void> *helperArg) {\n";
   varyInvocation
      << "   auto *variedColNamesAndTags = reinterpret_cast<std::shared_ptr<std::pair<std::vector<std::string>, "
         "std::vector<std::string>>> *>(helperArg);"
      << "   ROOT::Internal::RDF::JitVariationHelper<" << (isSingleColumn ? "true" : "false") << ">(" << funcName
      << ", "
      << "inputColNames, "
      << "colRegister, "
      << "lm, "
      << "reinterpret_cast<ROOT::Internal::RDF::RJittedVariation *>(jittedVariation), "
      << "(*variedColNamesAndTags)->first, "
      << "(*variedColNamesAndTags)->second"
      << ");\n}\n";
   lm.RegisterJitHelperCall(
      varyInvocation.str(), std::make_unique<ROOT::Internal::RDF::RColumnRegister>(colRegister), parsedExpr.fUsedCols,
      jittedVariation,
      std::make_shared<std::pair<std::vector<std::string>, std::vector<std::string>>>(colNames, variationTags));
   return jittedVariation;
}

/// Check the column names, variation tags and variation name of a Vary invocation and throw in
/// case of errors. Shared by the jitted and the function-call Vary paths.
void CheckVariationNames(const std::vector<std::string> &colNames, const std::vector<std::string> &variationTags,
                         std::string_view variationName, const RColumnRegister &colRegister,
                         const ColumnNames_t &dataSourceColumns)
{
   R__ASSERT(!variationTags.empty() && "Must have at least one variation.");
   R__ASSERT(!colNames.empty() && "Must have at least one varied column.");
   R__ASSERT(!variationName.empty() && "Must provide a variation name.");

   for (auto &colName : colNames) {
      CheckValidCppVarName(colName, "Vary");
      CheckForDefinition("Vary", colName, colRegister, dataSourceColumns);
   }
   CheckValidCppVarName(variationName, "Vary");

   // when varying multiple columns, they must be different columns
   if (colNames.size() > 1) {
      std::set<std::string> uniqueCols(colNames.begin(), colNames.end());
      if (uniqueCols.size() != colNames.size())
         throw std::logic_error("A column name was passed to the same Vary invocation multiple times.");
   }
}

/// Book a Vary whose expression is a call to the named C++ function with the given columns as
/// arguments, i.e. the equivalent of BookVariationJit on the expression `funcName(col0, col1, ...)`
/// (the function must return an RVec of varied values for a single column, or a RVec of RVecs for
/// several columns varied in lockstep).
/// If the function can be resolved from interpreter metadata without code generation, the variation
/// is booked with a jitted registrator that is shared by all functions with the same signature (the
/// function address and the varied column names/tags travel as runtime data).
/// Otherwise this falls back to BookVariationJit on the equivalent string expression.
RColumnRegister BookVariationFuncString(const std::vector<std::string> &colNames, std::string_view funcName,
                                        const ColumnNames_t &columns, const std::vector<std::string> &variationTags,
                                        std::string_view variationName, RColumnRegister &colRegister, RLoopManager &lm,
                                        RDataSource *ds, bool isSingleColumn)
{
   if (!IsCppFunctionName(funcName)) {
      throw std::runtime_error("RDataFrame::Vary: \"" + std::string(funcName) +
                               "\" is not a valid C++ function name. This overload takes the name of a function "
                               "that is called with the given columns as arguments; to vary with a C++ expression, "
                               "use Vary(colName, expression, variationTags, variationName).");
   }

   CheckVariationNames(colNames, variationTags, variationName, colRegister,
                       ds ? ds->GetColumnNames() : ColumnNames_t{});

   const auto inputColNames = GetValidatedColumnNames(lm, columns.size(), columns, colRegister, ds);
   const auto colTypes = GetValidatedArgTypes(inputColNames, colRegister, nullptr, ds, "Vary", /*vector2RVec=*/true);

   RFuncCallInfo info;
   if (TryResolveFuncCall(std::string(funcName), colTypes, info) && IsRVecTypeName(info.fRetTypeName)) {
      std::string fnPtrType;
      const auto lambda = FuncWrapperLambda(info, colTypes, fnPtrType);
      const auto isSingleColumnStr = isSingleColumn ? "true" : "false";

      // As in BookDefineFunc, the body only depends on the function signature: the address and the
      // varied column names/tags travel in helperArg, so one jitted registrator is shared by all
      // functions with the same signature.
      std::string varyInvocation =
         "(const std::vector<std::string> &inputColNames, ROOT::Internal::RDF::RColumnRegister &colRegister, "
         "ROOT::Detail::RDF::RLoopManager &lm, void *jittedVariation, std::shared_ptr<void> *helperArg) {\n"
         "   auto *args = reinterpret_cast<ROOT::Internal::RDF::RVariationFuncArgs *>((*helperArg).get());\n"
         "   auto fn = reinterpret_cast<" + fnPtrType + ">(args->fFunction);\n"
         "   ROOT::Internal::RDF::JitVariationHelper<" + isSingleColumnStr + ">(\n"
         "      " + lambda + ",\n"
         "      inputColNames, colRegister, lm, "
         "reinterpret_cast<ROOT::Internal::RDF::RJittedVariation *>(jittedVariation),\n"
         "      args->fVariedColumns, args->fVariationTags);\n}\n";

      auto jittedVariation = std::make_shared<RJittedVariation>(
         colNames, variationName, variationTags, info.fRetTypeName, colRegister, lm, inputColNames);
      auto args = std::make_shared<RVariationFuncArgs>();
      args->fFunction = info.fAddress;
      args->fVariedColumns = colNames;
      args->fVariationTags = variationTags;
      lm.RegisterJitHelperCall(varyInvocation, std::make_unique<RColumnRegister>(colRegister), inputColNames,
                               jittedVariation, args);
      RColumnRegister newCols(colRegister);
      newCols.AddVariation(std::move(jittedVariation));
      return newCols;
   }

   // Fallback: book the equivalent string expression on the regular jitted path
   // (the expression is not brace-enclosed, so varyColType is unused by the wrapper generation).
   const auto varyColType = GetColumnTypeForBooking(colRegister, ds, colNames[0]);
   auto jittedVariation =
      BookVariationJit(colNames, variationName, variationTags, MakeFuncCallExpression(funcName, inputColNames), lm, ds,
                       colRegister, isSingleColumn, varyColType);
   RColumnRegister newCols(colRegister);
   newCols.AddVariation(std::move(jittedVariation));
   return newCols;
}

// Jit and call something equivalent to "this->BuildAndBook<ColTypes...>(params...)"
// (see comments in the body for actual jitted code)
std::string JitBuildAction(const ColumnNames_t &cols, const std::type_info &helperArgType, const std::type_info &at,
                           TTree *tree, const unsigned int nSlots, const RColumnRegister &colRegister, RDataSource *ds,
                           const bool vector2RVec)
{
   // retrieve type of action as a string
   auto actionTypeClass = TClass::GetClass(at);
   if (!actionTypeClass) {
      std::string exceptionText = "An error occurred while inferring the action type of the operation.";
      throw std::runtime_error(exceptionText);
   }
   const std::string actionTypeName = actionTypeClass->GetName();
   const std::string actionTypeNameBase = actionTypeName.substr(actionTypeName.rfind(':') + 1);

   // retrieve type of result of the action as a string
   const auto helperArgTypeName = TypeID2TypeName(helperArgType);
   if (helperArgTypeName.empty()) {
      ThrowJitBuildActionHelperTypeError(actionTypeNameBase, helperArgType);
   }

   // Build a call to CallBuildAction with the appropriate argument. When run through the interpreter, this code will
   // just-in-time create an RAction object and it will assign it to its corresponding RJittedAction.
   std::stringstream createAction_str;
   createAction_str << "(const std::vector<std::string> &colNames, "
                    << "ROOT::Internal::RDF::RColumnRegister &colRegister, "
                    << "ROOT::Detail::RDF::RLoopManager &lm, "
                    << "void *jittedAction, "
                    << "std::shared_ptr<void> *helperArg) {\n";
   createAction_str << "   ROOT::Internal::RDF::CallBuildAction<" << actionTypeName;
   const auto columnTypeNames = GetValidatedArgTypes(cols, colRegister, tree, ds, actionTypeNameBase, vector2RVec);
   for (auto &colType : columnTypeNames)
      createAction_str << ", " << colType;
   createAction_str << ">("
                    << "colNames, "
                    << "colRegister, "
                    << "lm, "
                    << "reinterpret_cast<ROOT::Internal::RDF::RJittedAction *>(jittedAction), " << nSlots << ", "
                    << "reinterpret_cast<std::shared_ptr<" << helperArgTypeName << "> *>(helperArg)"
                    << ");\n}\n";
   return createAction_str.str();
}

bool AtLeastOneEmptyString(const std::vector<std::string_view> strings)
{
   for (const auto &s : strings) {
      if (s.empty())
         return true;
   }
   return false;
}

std::shared_ptr<RNodeBase> UpcastNode(std::shared_ptr<RNodeBase> ptr)
{
   return ptr;
}

/// Given the desired number of columns and the user-provided list of columns:
/// * fallback to using the first nColumns default columns if needed (or throw if nColumns > nDefaultColumns)
/// * check that selected column names refer to valid branches, custom columns or datasource columns (throw if not)
/// * replace column names from aliases by the actual column name
/// Return the list of selected column names.
ColumnNames_t GetValidatedColumnNames(RLoopManager &lm, const unsigned int nColumns, const ColumnNames_t &columns,
                                      const RColumnRegister &colRegister, RDataSource *ds)
{
   auto selectedColumns = SelectColumns(nColumns, columns, lm.GetDefaultColumnNames());

   for (auto &col : selectedColumns) {
      col = colRegister.ResolveAlias(col);
   }

   // Complain if there are still unknown columns at this point
   auto unknownColumns = FindUnknownColumns(selectedColumns, colRegister, ds ? ds->GetColumnNames() : ColumnNames_t{});

   if (!unknownColumns.empty()) {
      // Some columns are still unknown, we need to understand if the error
      // should be printed or if the user requested to explicitly disable it.
      // Look for a possible overlap between the unknown columns and the
      // columns we should ignore for the purpose of the following exception
      std::set<std::string> intersection;
      const auto &colsToIgnore = lm.GetSuppressErrorsForMissingBranches();
      std::sort(unknownColumns.begin(), unknownColumns.end());
      std::set_intersection(unknownColumns.cbegin(), unknownColumns.cend(), colsToIgnore.cbegin(), colsToIgnore.cend(),
                            std::inserter(intersection, intersection.begin()));
      if (intersection.empty()) {
         std::string errMsg = std::string("Unknown column") + (unknownColumns.size() > 1 ? "s: " : ": ");
         for (auto &unknownColumn : unknownColumns)
            errMsg += '"' + unknownColumn + "\", ";
         errMsg.resize(errMsg.size() - 2); // remove last ", "
         throw std::runtime_error(errMsg);
      }
   }

   return selectedColumns;
}

std::vector<std::string> GetValidatedArgTypes(const ColumnNames_t &colNames, const RColumnRegister &colRegister,
                                              TTree *tree, RDataSource *ds, const std::string &context,
                                              bool vector2RVec)
{
   auto toCheckedArgType = [&](const std::string &c) {
      // `c` can be an alias (e.g. an alias with systematic variations is not resolved at booking time): the type of
      // an alias is the type of the column it ultimately points to
      const auto resolvedColName = colRegister.ResolveAliasFully(c);
      RDFDetail::RDefineBase *define = colRegister.GetDefine(resolvedColName);
      const auto colType = ColumnName2ColumnTypeName(std::string(resolvedColName), tree, ds, define, vector2RVec);
      if (colType.rfind("CLING_UNKNOWN_TYPE", 0) == 0) { // the interpreter does not know this type
         const auto msg =
            "The type of custom column \"" + c + "\" (" + colType.substr(19) +
            ") is not known to the interpreter, but a just-in-time-compiled " + context +
            " call requires this column. Make sure to create and load ROOT dictionaries for this column's class.";
         throw std::runtime_error(msg);
      }
      return colType;
   };
   std::vector<std::string> colTypes;
   colTypes.reserve(colNames.size());
   std::transform(colNames.begin(), colNames.end(), std::back_inserter(colTypes), toCheckedArgType);
   return colTypes;
}

/// If the expression is a plain numeric literal (e.g. "4", "-1", "0.5", "1e-3"), return its value.
/// The kind follows the C++ literal rules: only digits give an integer, a '.' and/or an exponent give
/// a floating-point value.
std::optional<RNumericLiteral> ParseNumericLiteral(std::string_view expression)
{
   auto isDigit = [](char c) { return c >= '0' && c <= '9'; };
   auto isSpace = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
   const auto n = expression.size();
   size_t i = 0;
   while (i < n && isSpace(expression[i]))
      ++i;
   const auto begin = i;
   if (i < n && (expression[i] == '+' || expression[i] == '-'))
      ++i;
   size_t nDigits = 0;
   while (i < n && isDigit(expression[i])) {
      ++i;
      ++nDigits;
   }
   bool isFloat = false;
   if (i < n && expression[i] == '.') {
      isFloat = true;
      ++i;
      while (i < n && isDigit(expression[i])) {
         ++i;
         ++nDigits;
      }
   }
   if (nDigits == 0)
      return std::nullopt;
   if (i < n && (expression[i] == 'e' || expression[i] == 'E')) {
      isFloat = true;
      ++i;
      if (i < n && (expression[i] == '+' || expression[i] == '-'))
         ++i;
      size_t nExpDigits = 0;
      while (i < n && isDigit(expression[i])) {
         ++i;
         ++nExpDigits;
      }
      if (nExpDigits == 0)
         return std::nullopt;
   }
   const auto end = i;
   while (i < n && isSpace(expression[i]))
      ++i;
   if (i != n)
      return std::nullopt;

   RNumericLiteral result;
   const std::string lit(expression.substr(begin, end - begin));
   if (isFloat) {
      result.d = std::strtod(lit.c_str(), nullptr);
   } else {
      errno = 0;
      result.i = std::strtoll(lit.c_str(), nullptr, 10);
      if (errno == ERANGE)
         return std::nullopt;
      result.isInt = true;
   }
   return result;
}

/// If the expression is of the form colName[<integer literal|identifier>], return its parts.
std::optional<RRvecAccess> ParseRVecAccess(std::string_view expression)
{
   auto isIdentChar = [](char c, bool first) {
      return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || (!first && c >= '0' && c <= '9');
   };
   const auto trim = [](std::string_view s) {
      const auto b = s.find_first_not_of(" \t\n\r");
      if (b == std::string_view::npos)
         return std::string_view{};
      return s.substr(b, s.find_last_not_of(" \t\n\r") - b + 1);
   };
   const std::string_view s = trim(expression);
   const auto lb = s.find('[');
   if (s.empty() || lb == std::string_view::npos || s.back() != ']' || s.find('[', lb + 1) != std::string_view::npos)
      return std::nullopt;

   RRvecAccess access;
   access.vecCol = trim(s.substr(0, lb));
   const std::string idx(trim(s.substr(lb + 1, s.size() - lb - 2)));
   if (access.vecCol.empty() || idx.empty())
      return std::nullopt;
   for (size_t i = 0; i < access.vecCol.size(); ++i)
      if (!isIdentChar(access.vecCol[i], i == 0))
         return std::nullopt;

   if (const auto literal = ParseNumericLiteral(idx); literal && literal->isInt) {
      access.idxIsLiteral = true;
      access.idxValue = literal->i;
      access.idx = idx;
      return access;
   }
   for (size_t i = 0; i < idx.size(); ++i)
      if (!isIdentChar(idx[i], i == 0))
         return std::nullopt;
   access.idx = idx;
   return access;
}

/// If the expression is of one of the forms described in RSimpleFilterExpr, return its parts.
/// Return std::nullopt otherwise.
std::optional<RSimpleFilterExpr> ParseSimpleFilterExpr(std::string_view expression)
{
   auto isIdentChar = [](char c, bool first) {
      return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || (!first && c >= '0' && c <= '9');
   };
   auto isIdentifier = [&isIdentChar](std::string_view s) {
      if (s.empty())
         return false;
      for (auto i = 0u; i < s.size(); ++i)
         if (!isIdentChar(s[i], i == 0))
            return false;
      return true;
   };
   const auto trim = [](std::string_view s) {
      const auto b = s.find_first_not_of(" \t\n\r");
      if (b == std::string_view::npos)
         return std::string_view{};
      return s.substr(b, s.find_last_not_of(" \t\n\r") - b + 1);
   };

   const std::string_view s = trim(expression);
   if (s.empty())
      return std::nullopt;

   // comparison of a column with a numeric literal: colName <op> <number>
   for (auto i = 0u; i < s.size(); ++i) {
      const char c = s[i];
      if (c != '>' && c != '<' && c != '=' && c != '!')
         continue;
      std::string_view op;
      if (c == '>' || c == '<')
         op = s.substr(i, i + 1 < s.size() && s[i + 1] == '=' ? 2 : 1);
      else if (i + 1 < s.size() && s[i + 1] == '=')
         op = s.substr(i, 2); // '==' and '!=' are the only operators starting with '=' or '!'
      else
         break; // e.g. the '!' of a negation or a stray '=': not a comparison
      const std::string_view col = trim(s.substr(0, i));
      const auto value = ParseNumericLiteral(trim(s.substr(i + op.size())));
      if (!isIdentifier(col) || !value)
         break;
      RSimpleFilterExpr result;
      result.kind = RSimpleFilterExpr::Kind::Comparison;
      result.op = op == ">"    ? RSimpleFilterExpr::Op::GT
                  : op == ">=" ? RSimpleFilterExpr::Op::GE
                  : op == "<"  ? RSimpleFilterExpr::Op::LT
                  : op == "<=" ? RSimpleFilterExpr::Op::LE
                  : op == "==" ? RSimpleFilterExpr::Op::EQ
                               : RSimpleFilterExpr::Op::NE;
      result.col = col;
      result.value = *value;
      return result;
   }

   // column or negated column
   const bool negate = s.front() == '!';
   const std::string_view col = trim(negate ? s.substr(1) : s);
   if (!isIdentifier(col))
      return std::nullopt;

   RSimpleFilterExpr result;
   result.kind = negate ? RSimpleFilterExpr::Kind::NotBool : RSimpleFilterExpr::Kind::Bool;
   result.col = col;
   return result;
}

namespace {
/// Book the compiled filter and wrap it in the RJittedFilter that the jitted path would have produced:
/// the same bookkeeping as JitFilterHelper, performed at booking time rather than at jitting time.
template <typename F>
std::shared_ptr<ROOT::Detail::RDF::RJittedFilter>
BookFilterNoJit(F &&f, const std::string &col, const RColumnRegister &colRegister,
                std::shared_ptr<ROOT::Detail::RDF::RNodeBase> prevNode, std::string_view name,
                ROOT::Detail::RDF::RLoopManager &lm)
{
   const ColumnNames_t cols{col};
   auto jittedFilter = std::make_shared<ROOT::Detail::RDF::RJittedFilter>(
      &lm, name, Union(colRegister.GetVariationDeps(cols), prevNode->GetVariations()), std::move(prevNode));
   RColumnRegister colRegisterCopy(colRegister);
   JitFilterHelper(std::forward<F>(f), cols, colRegisterCopy, lm, jittedFilter.get());
   return jittedFilter;
}

/// Book the compiled filter for a "col <op> value" expression: the operator is selected at booking
/// time, and the literal value is captured with the type of the corresponding C++ literal (int, long
/// long or double) so that the comparison follows the same usual arithmetic conversions as the
/// jitted expression would.
template <typename T, typename V>
std::shared_ptr<ROOT::Detail::RDF::RJittedFilter>
BookComparisonFilter(const RSimpleFilterExpr &e, V value, const RColumnRegister &colRegister,
                     std::shared_ptr<ROOT::Detail::RDF::RNodeBase> prevNode, std::string_view name,
                     ROOT::Detail::RDF::RLoopManager &lm)
{
   switch (e.op) {
   case RSimpleFilterExpr::Op::GT:
      return BookFilterNoJit([value](const T x) { return x > value; }, e.col, colRegister, prevNode, name, lm);
   case RSimpleFilterExpr::Op::GE:
      return BookFilterNoJit([value](const T x) { return x >= value; }, e.col, colRegister, prevNode, name, lm);
   case RSimpleFilterExpr::Op::LT:
      return BookFilterNoJit([value](const T x) { return x < value; }, e.col, colRegister, prevNode, name, lm);
   case RSimpleFilterExpr::Op::LE:
      return BookFilterNoJit([value](const T x) { return x <= value; }, e.col, colRegister, prevNode, name, lm);
   case RSimpleFilterExpr::Op::EQ:
      return BookFilterNoJit([value](const T x) { return x == value; }, e.col, colRegister, prevNode, name, lm);
   case RSimpleFilterExpr::Op::NE:
      return BookFilterNoJit([value](const T x) { return x != value; }, e.col, colRegister, prevNode, name, lm);
   }
   return nullptr; // unreachable
}
} // namespace

std::shared_ptr<ROOT::Detail::RDF::RJittedFilter>
BookSimpleFilter(const RSimpleFilterExpr &e, const std::string &colTypeName, const RColumnRegister &colRegister,
                 std::shared_ptr<ROOT::Detail::RDF::RNodeBase> prevNode, std::string_view name,
                 ROOT::Detail::RDF::RLoopManager &lm)
{
   const std::type_info *colId = nullptr;
   try {
      colId = &TypeName2TypeID(colTypeName);
   } catch (const std::exception &) {
      return nullptr; // unknown type: fall back to jitting
   }

   // "col" / "!col": the jitted expression evaluates to (the negation of) the column value,
   // which must be a bool
   if (e.kind != RSimpleFilterExpr::Kind::Comparison) {
      if (*colId != typeid(bool))
         return nullptr;
      return e.kind == RSimpleFilterExpr::Kind::Bool
                ? BookFilterNoJit([](const bool b) { return b; }, e.col, colRegister, prevNode, name, lm)
                : BookFilterNoJit([](const bool b) { return !b; }, e.col, colRegister, prevNode, name, lm);
   }

   // "col <op> <number>" on a scalar column: dispatch on the column type and on the type of the
   // C++ literal the number corresponds to (int, long long or double, see ParseNumericLiteral)
   auto bookTyped = [&](auto xTag) -> std::shared_ptr<ROOT::Detail::RDF::RJittedFilter> {
      using T = typename decltype(xTag)::type;
      if (!e.value.isInt)
         return BookComparisonFilter<T>(e, e.value.d, colRegister, prevNode, name, lm);
      if (e.value.i >= std::numeric_limits<int>::min() && e.value.i <= std::numeric_limits<int>::max())
         return BookComparisonFilter<T>(e, static_cast<int>(e.value.i), colRegister, prevNode, name, lm);
      return BookComparisonFilter<T>(e, e.value.i, colRegister, prevNode, name, lm);
   };
   if (*colId == typeid(bool))
      return bookTyped(RTypeTag<bool>{});
   if (*colId == typeid(char))
      return bookTyped(RTypeTag<char>{});
   if (*colId == typeid(signed char))
      return bookTyped(RTypeTag<signed char>{});
   if (*colId == typeid(unsigned char))
      return bookTyped(RTypeTag<unsigned char>{});
   if (*colId == typeid(short))
      return bookTyped(RTypeTag<short>{});
   if (*colId == typeid(unsigned short))
      return bookTyped(RTypeTag<unsigned short>{});
   if (*colId == typeid(int))
      return bookTyped(RTypeTag<int>{});
   if (*colId == typeid(unsigned int))
      return bookTyped(RTypeTag<unsigned int>{});
   if (*colId == typeid(long))
      return bookTyped(RTypeTag<long>{});
   if (*colId == typeid(unsigned long))
      return bookTyped(RTypeTag<unsigned long>{});
   if (*colId == typeid(long long))
      return bookTyped(RTypeTag<long long>{});
   if (*colId == typeid(unsigned long long))
      return bookTyped(RTypeTag<unsigned long long>{});
   if (*colId == typeid(float))
      return bookTyped(RTypeTag<float>{});
   if (*colId == typeid(double))
      return bookTyped(RTypeTag<double>{});

   return nullptr;
}

std::shared_ptr<ROOT::Detail::RDF::RJittedFilter>
BookFilterString(std::string_view expression, std::string_view name,
                 std::shared_ptr<ROOT::Detail::RDF::RNodeBase> prevNode, const RColumnRegister &colRegister,
                 RLoopManager &lm, RDataSource *ds)
{
   if (const auto simpleExpr = ParseSimpleFilterExpr(expression)) {
      std::shared_ptr<ROOT::Detail::RDF::RJittedFilter> typedFilter;
      try {
         const auto colType = GetColumnTypeForBooking(colRegister, ds, simpleExpr->col);
         typedFilter = BookSimpleFilter(*simpleExpr, colType, colRegister, prevNode, name, lm);
      } catch (const std::exception &) {
         // unknown column or type: fall back to jitting
      }
      if (typedFilter)
         return typedFilter;
   }
   return BookFilterJit(prevNode, name, expression, colRegister, nullptr, ds);
}

/// Book a Filter whose selection is a call to the named C++ function with the given columns as
/// arguments, i.e. the equivalent of BookFilterString on the expression `funcName(col0, col1, ...)`.
/// If the function can be resolved from interpreter metadata without code generation, the filter is
/// booked with a jitted registrator that is shared by all functions with the same signature (the
/// function address travels as runtime data) and no wrapper function is jitted.
/// Otherwise this falls back to BookFilterJit on the equivalent string expression.
std::shared_ptr<RDFDetail::RJittedFilter>
BookFilterFuncString(std::string_view funcName, const ColumnNames_t &columns, std::string_view name,
                     std::shared_ptr<RDFDetail::RNodeBase> prevNode, const RColumnRegister &colRegister,
                     RLoopManager &lm, RDataSource *ds)
{
   if (!IsCppFunctionName(funcName)) {
      throw std::runtime_error("RDataFrame::Filter: \"" + std::string(funcName) +
                               "\" is not a valid C++ function name. This overload takes the name of a function that "
                               "is called with the given columns as arguments; to filter with a C++ expression, use "
                               "Filter(expression, name).");
   }

   const auto colNames = GetValidatedColumnNames(lm, columns.size(), columns, colRegister, ds);
   const auto colTypes = GetValidatedArgTypes(colNames, colRegister, nullptr, ds, "Filter", /*vector2RVec=*/true);

   RFuncCallInfo info;
   if (TryResolveFuncCall(std::string(funcName), colTypes, info) && IsBoolTypeName(info.fRetTypeName)) {
      std::string fnPtrType;
      const auto lambda = FuncWrapperLambda(info, colTypes, fnPtrType);

      // As in BookDefineFunc, the body only depends on the function signature (the address travels
      // in helperArg), so one jitted registrator is shared by all functions with the same signature.
      std::string filterInvocation =
         "(const std::vector<std::string> &colNames, ROOT::Internal::RDF::RColumnRegister &colRegister, "
         "ROOT::Detail::RDF::RLoopManager &lm, void *jittedFilter, std::shared_ptr<void> *helperArg) {\n"
         "   auto fn = reinterpret_cast<" + fnPtrType + ">((*helperArg).get());\n"
         "   ROOT::Internal::RDF::JitFilterHelper(\n"
         "      " + lambda + ",\n"
         "      colNames, colRegister, lm, reinterpret_cast<ROOT::Detail::RDF::RJittedFilter *>(jittedFilter));\n}\n";

      const auto variationDeps = Union(colRegister.GetVariationDeps(colNames), prevNode->GetVariations());
      auto jittedFilter = std::make_shared<RDFDetail::RJittedFilter>(&lm, name, variationDeps, prevNode);
      lm.RegisterJitHelperCall(filterInvocation, std::make_unique<RColumnRegister>(colRegister), colNames, jittedFilter,
                               std::shared_ptr<void>(info.fAddress, [](void *) {}));
      return jittedFilter;
   }

   // Fallback: book the equivalent string expression on the regular jitted path, e.g. Filter("func(a, b)", name)
   // for Filter("func", {"a", "b"}, name): identical semantics and error messages.
   return BookFilterJit(prevNode, name, MakeFuncCallExpression(funcName, colNames), colRegister, nullptr, ds);
}

void CheckForDuplicateSnapshotColumns(const ColumnNames_t &cols)
{
   std::unordered_set<std::string> uniqueCols;
   for (auto &col : cols) {
      if (!uniqueCols.insert(col).second) {
         const auto msg = "Error: column \"" + col +
                          "\" was passed to Snapshot twice. This is not supported: only one of the columns would be "
                          "readable with RDataFrame.";
         throw std::logic_error(msg);
      }
   }
}

void CheckSnapshotOptionsFormatCompatibility(const ROOT::RDF::RSnapshotOptions &opts)
{
   const ROOT::RDF::RSnapshotOptions defaultSnapshotOpts;
   std::string optionName;

   if (opts.fOutputFormat == ROOT::RDF::ESnapshotOutputFormat::kTTree ||
       opts.fOutputFormat == ROOT::RDF::ESnapshotOutputFormat::kDefault) {
      if (opts.fApproxZippedClusterSize != defaultSnapshotOpts.fApproxZippedClusterSize) {
         optionName = "fApproxZippedClusterSize";
      } else if (opts.fMaxUnzippedClusterSize != defaultSnapshotOpts.fMaxUnzippedClusterSize) {
         optionName = "fMaxUnzippedClusterSize";
      } else if (opts.fInitialUnzippedPageSize != defaultSnapshotOpts.fInitialUnzippedPageSize) {
         optionName = "fInitialUnzippedPageSize";
      } else if (opts.fMaxUnzippedPageSize != defaultSnapshotOpts.fMaxUnzippedPageSize) {
         optionName = "fMaxUnzippedPageSize";
      } else if (opts.fEnablePageChecksums != defaultSnapshotOpts.fEnablePageChecksums) {
         optionName = "fEnablePageChecksums";
      } else if (opts.fEnableSamePageMerging != defaultSnapshotOpts.fEnableSamePageMerging) {
         optionName = "fEnableSamePageMerging";
      }

      if (!optionName.empty()) {
         Warning("Snapshot",
                 "The RNTuple-specific %s option in RSnapshotOptions has been set, but the output format is "
                 "set to TTree, so this option won't have any effect. Use the other options available in "
                 "RSnapshotOptions to "
                 "configure the output TTree. Alternatively, change fOutputFormat to snapshot to RNTuple instead.",
                 optionName.c_str());
      }
   } else if (opts.fOutputFormat == ROOT::RDF::ESnapshotOutputFormat::kRNTuple) {
      if (opts.fAutoFlush != defaultSnapshotOpts.fAutoFlush) {
         optionName = "fAutoFlush";
      } else if (opts.fSplitLevel != defaultSnapshotOpts.fSplitLevel) {
         optionName = "fSplitLevel";
      } else if (opts.fBasketSize != defaultSnapshotOpts.fBasketSize) {
         optionName = "fBasketSize";
      }

      if (!optionName.empty()) {
         Warning(
            "Snapshot",
            "The TTree-specific %s option in RSnapshotOptions has been set, but the output format is set to RNTuple, "
            "so this option won't have any effect. Use the fNTupleWriteOptions option available in RSnapshotOptions to "
            "configure the output RNTuple. Alternatively, change fOutputFormat to snapshot to TTree instead.",
            optionName.c_str());
      }
   }
}

/// Return copies of colsWithoutAliases and colsWithAliases with size branches for variable-sized array branches added
/// in the right positions (i.e. before the array branches that need them).
std::pair<std::vector<std::string>, std::vector<std::string>>
AddSizeBranches(ROOT::RDF::RDataSource *ds, std::vector<std::string> &&colsWithoutAliases,
                std::vector<std::string> &&colsWithAliases)
{
   TTree *tree{};
   if (auto treeDS = dynamic_cast<ROOT::Internal::RDF::RTTreeDS *>(ds))
      tree = treeDS->GetTree();
   if (!tree) // nothing to do
      return {std::move(colsWithoutAliases), std::move(colsWithAliases)};

   assert(colsWithoutAliases.size() == colsWithAliases.size());

   auto nCols = colsWithoutAliases.size();
   // Use index-iteration as we modify the vector during the iteration.
   for (std::size_t i = 0u; i < nCols; ++i) {
      const auto &colName = colsWithoutAliases[i];

      auto *b = tree->GetBranch(colName.c_str());
      if (!b) // try harder
         b = tree->FindBranch(colName.c_str());

      if (!b)
         continue;

      auto *leaves = b->GetListOfLeaves();
      if (b->IsA() != TBranch::Class() || leaves->GetEntries() != 1)
         continue; // this branch is not a variable-sized array, nothing to do

      TLeaf *countLeaf = static_cast<TLeaf *>(leaves->At(0))->GetLeafCount();
      if (!countLeaf || IsStrInVec(countLeaf->GetName(), colsWithoutAliases))
         continue; // not a variable-sized array or the size branch is already there, nothing to do

      // otherwise we must insert the size in colsWithoutAliases _and_ colsWithAliases
      colsWithoutAliases.insert(colsWithoutAliases.begin() + i, countLeaf->GetName());
      colsWithAliases.insert(colsWithAliases.begin() + i, countLeaf->GetName());
      ++nCols;
      ++i; // as we inserted an element in the vector we iterate over, we need to move the index forward one extra time
   }

   return {std::move(colsWithoutAliases), std::move(colsWithAliases)};
}

void RemoveDuplicates(ColumnNames_t &columnNames)
{
   std::set<std::string> uniqueCols;
   columnNames.erase(
      std::remove_if(columnNames.begin(), columnNames.end(),
                     [&uniqueCols](const std::string &colName) { return !uniqueCols.insert(colName).second; }),
      columnNames.end());
}

void RemoveRNTupleSubfields(ColumnNames_t &columnNames)
{
   ColumnNames_t parentFields;

   std::copy_if(columnNames.cbegin(), columnNames.cend(), std::back_inserter(parentFields),
                [](const std::string &colName) { return colName.find('.') == std::string::npos; });

   columnNames.erase(std::remove_if(columnNames.begin(), columnNames.end(),
                                    [&parentFields](const std::string &colName) {
                                       if (colName.find('.') == std::string::npos)
                                          return false;
                                       const auto parentFieldName = colName.substr(0, colName.find_first_of('.'));
                                       return std::find(parentFields.cbegin(), parentFields.cend(), parentFieldName) !=
                                              parentFields.end();
                                    }),
                     columnNames.end());
}

#ifdef R__HAS_ROOT7
namespace {
enum class RHistColKind { None, Float, Double, Int, RVecFloat };

RHistColKind ClassifyRHistColumn(const RColumnRegister &colRegister, RDataSource *ds, std::string_view column,
                                 const std::type_info *&id)
{
   id = nullptr;
   try {
      id = &TypeName2TypeID(GetColumnTypeForBooking(colRegister, ds, column));
   } catch (const std::exception &) {
      return RHistColKind::None;
   }
   if (*id == typeid(float))
      return RHistColKind::Float;
   if (*id == typeid(double))
      return RHistColKind::Double;
   if (*id == typeid(int))
      return RHistColKind::Int;
   if (*id == typeid(ROOT::VecOps::RVec<float>))
      return RHistColKind::RVecFloat;
   return RHistColKind::None;
}

template <typename BinContentType>
std::optional<RResultPtr<ROOT::Experimental::RHist<BinContentType>>>
BookRHist1DInferredImpl(std::shared_ptr<ROOT::Experimental::RHist<BinContentType>> h, const ColumnNames_t &columnList,
                        std::string_view wName, bool weighted, std::shared_ptr<RDFDetail::RNodeBase> prevNode,
                        RLoopManager &lm, RColumnRegister &colRegister)
{
   if (columnList.size() != 1)
      return std::nullopt;
   auto *ds = lm.GetDataSource();
   const std::type_info *colId = nullptr;
   const auto xKind = ClassifyRHistColumn(colRegister, ds, columnList.front(), colId);
   if (xKind == RHistColKind::None)
      return std::nullopt;

   enum class WKind { None, Float, Double };
   WKind wKind = WKind::None;
   if (weighted) {
      const std::type_info *wId = nullptr;
      const auto wClass = ClassifyRHistColumn(colRegister, ds, wName, wId);
      if (wClass == RHistColKind::Float)
         wKind = WKind::Float;
      else if (wClass == RHistColKind::Double)
         wKind = WKind::Double;
      else
         return std::nullopt;
   }

   auto book = [&](auto xTag, auto wTag) -> RResultPtr<ROOT::Experimental::RHist<BinContentType>> {
      using X = typename decltype(xTag)::type;
      using W = typename decltype(wTag)::type;
      ColumnNames_t cols = columnList;
      if (weighted)
         cols.push_back(std::string(wName));
      const auto nCols = weighted ? 2u : 1u;
      const auto valid = GetValidatedColumnNames(lm, nCols, cols, colRegister, ds);
      if (ds) {
         if (weighted)
            AddDSColumns(valid, lm, *ds, ROOT::TypeTraits::TypeList<X, W>{}, colRegister);
         else
            AddDSColumns(valid, lm, *ds, ROOT::TypeTraits::TypeList<X>{}, colRegister);
      }
      const auto nSlots = lm.GetNSlots();
      if (weighted) {
         auto action = BuildAction<X, W>(valid, h, nSlots, prevNode, ActionTags::HistWithWeight{}, colRegister);
         return MakeResultPtr(h, lm, std::move(action));
      } else {
         auto action = BuildAction<X>(valid, h, nSlots, prevNode, ActionTags::Hist{}, colRegister);
         return MakeResultPtr(h, lm, std::move(action));
      }
   };

   auto bookWithWeight = [&](auto xTag) -> std::optional<RResultPtr<ROOT::Experimental::RHist<BinContentType>>> {
      if (!weighted)
         return book(xTag, RTypeTag<double>{});
      if (wKind == WKind::Float)
         return book(xTag, RTypeTag<float>{});
      return book(xTag, RTypeTag<double>{});
   };

   switch (xKind) {
   case RHistColKind::Float: return bookWithWeight(RTypeTag<float>{});
   case RHistColKind::Double: return bookWithWeight(RTypeTag<double>{});
   case RHistColKind::Int: return bookWithWeight(RTypeTag<int>{});
   case RHistColKind::RVecFloat: return bookWithWeight(RTypeTag<ROOT::VecOps::RVec<float>>{});
   default: return std::nullopt;
   }
}
} // namespace

std::optional<RResultPtr<ROOT::Experimental::RHist<ROOT::Experimental::RBinWithError>>>
BookRHist1DInferred(std::shared_ptr<ROOT::Experimental::RHist<ROOT::Experimental::RBinWithError>> h,
                    const ColumnNames_t &columnList, std::string_view wName, bool weighted,
                    std::shared_ptr<RDFDetail::RNodeBase> prevNode, RLoopManager &lm, RColumnRegister &colRegister)
{
   return BookRHist1DInferredImpl(h, columnList, wName, weighted, std::move(prevNode), lm, colRegister);
}

std::optional<RResultPtr<ROOT::Experimental::RHist<double>>>
BookRHist1DInferred(std::shared_ptr<ROOT::Experimental::RHist<double>> h, const ColumnNames_t &columnList,
                    std::string_view wName, bool weighted, std::shared_ptr<RDFDetail::RNodeBase> prevNode,
                    RLoopManager &lm, RColumnRegister &colRegister)
{
   return BookRHist1DInferredImpl(h, columnList, wName, weighted, std::move(prevNode), lm, colRegister);
}

std::optional<RResultPtr<ROOT::Experimental::RHist<float>>>
BookRHist1DInferred(std::shared_ptr<ROOT::Experimental::RHist<float>> h, const ColumnNames_t &columnList,
                    std::string_view wName, bool weighted, std::shared_ptr<RDFDetail::RNodeBase> prevNode,
                    RLoopManager &lm, RColumnRegister &colRegister)
{
   return BookRHist1DInferredImpl(h, columnList, wName, weighted, std::move(prevNode), lm, colRegister);
}
#endif

} // namespace RDF
} // namespace Internal
} // namespace ROOT

namespace {
void AddDataSourceColumn(const std::string &colName, const std::type_info &typeID, ROOT::Detail::RDF::RLoopManager &lm,
                         ROOT::RDF::RDataSource &ds, ROOT::Internal::RDF::RColumnRegister &colRegister)
{

   if (colRegister.IsDefineOrAlias(colName))
      return;

   if (lm.HasDataSourceColumnReaders(colName, typeID))
      return;

   if (!ds.HasColumn(colName) &&
       lm.GetSuppressErrorsForMissingBranches().find(colName) == lm.GetSuppressErrorsForMissingBranches().end())
      return;

   const auto nSlots = lm.GetNSlots();
   std::vector<std::unique_ptr<ROOT::Detail::RDF::RColumnReaderBase>> colReaders;
   colReaders.reserve(nSlots);
   // TODO consider changing the interface so we return all of these for all slots in one go
   for (auto slot = 0u; slot < nSlots; ++slot)
      colReaders.emplace_back(
         ROOT::Internal::RDF::CreateColumnReader(ds, slot, colName, typeID, /*treeReader*/ nullptr));

   lm.AddDataSourceColumnReaders(colName, std::move(colReaders), typeID);
}
} // namespace

void ROOT::Internal::RDF::AddDSColumns(const std::vector<std::string> &colNames, ROOT::Detail::RDF::RLoopManager &lm,
                                       ROOT::RDF::RDataSource &ds,
                                       const std::vector<const std::type_info *> &colTypeIDs,
                                       ROOT::Internal::RDF::RColumnRegister &colRegister)
{
   auto nCols = colNames.size();
   assert(nCols == colTypeIDs.size() && "Must provide exactly one column type for each column to create");
   for (decltype(nCols) i{}; i < nCols; i++) {
      AddDataSourceColumn(colNames[i], *colTypeIDs[i], lm, ds, colRegister);
   }
}
