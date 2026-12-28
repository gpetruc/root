#include <ROOT/RDataFrame.hxx>
#include <ROOT/RVec.hxx>
#include <TInterpreter.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <stdexcept>
#include <string>

namespace {

void DeclareTestFunctions()
{
   static bool done = false;
   if (done)
      return;
   done = true;
   gInterpreter->Declare("#include <ROOT/RVec.hxx>");
   gInterpreter->Declare("double tdfFuncSum(double a, double b) { return a + b; }");
   // built-in argument conversions: float column, double parameter
   gInterpreter->Declare("double tdfFuncScale(float x, double k) { return k * x; }");
   gInterpreter->Declare("double tdfFuncOverload(float x) { return x; }");
   gInterpreter->Declare("double tdfFuncOverload(double x) { return 2 * x; }");
   gInterpreter->Declare("double tdfFuncConst() { return 42.; }");
   gInterpreter->Declare("double tdfFuncPair(double a, double b) { return 10 * a + b; }");
   gInterpreter->Declare("ROOT::RVec<float> tdfFuncScaleRVec(const ROOT::RVec<float> &v, float k) "
                        "{ ROOT::RVec<float> r(v.size()); "
                        "for (unsigned int i = 0; i < v.size(); ++i) r[i] = k * v[i]; return r; }");
}

} // namespace

// Define(name, "func", cols) must be equivalent to Define(name, "func(cols...)") and to the
// compiled Define(name, func, cols).
TEST(RDFDefineFunc, MatchesStringExpression)
{
   DeclareTestFunctions();
   ROOT::RDataFrame df(4);
   auto d = df.Define("a", [] { return 1.5f; }).Define("b", [] { return 2.; });
   auto viaExpr = d.Define("z", "tdfFuncSum(a, b)");
   auto viaFunc = d.Define("z", "tdfFuncSum", {"a", "b"});

   EXPECT_EQ(*viaExpr.Mean<double>("z"), *viaFunc.Mean<double>("z"));
   EXPECT_DOUBLE_EQ(*viaFunc.Mean<double>("z"), 3.5);
   EXPECT_EQ(viaFunc.GetColumnType("z"), viaExpr.GetColumnType("z"));
   // typed (compiled) action on the result
   EXPECT_DOUBLE_EQ(*viaFunc.Sum<double>("z"), 4 * 3.5);
}

TEST(RDFDefineFunc, ArgumentConversions)
{
   DeclareTestFunctions();
   ROOT::RDataFrame df(2);
   auto d = df.Define("x", [] { return 2.f; }).Define("k", [] { return 3.; });
   auto viaExpr = d.Define("z", "tdfFuncScale(x, k)");
   auto viaFunc = d.Define("z", "tdfFuncScale", {"x", "k"});

   EXPECT_EQ(*viaExpr.Max<double>("z"), *viaFunc.Max<double>("z"));
   EXPECT_DOUBLE_EQ(*viaFunc.Max<double>("z"), 6.);
}

TEST(RDFDefineFunc, OverloadSelection)
{
   DeclareTestFunctions();
   ROOT::RDataFrame df(2);
   auto d = df.Define("f", [] { return 1.f; }).Define("dd", [] { return 1.; });
   // the float overload returns x, the double overload returns 2*x
   EXPECT_DOUBLE_EQ(*d.Define("o", "tdfFuncOverload", {"f"}).Max<double>("o"), 1.);
   EXPECT_DOUBLE_EQ(*d.Define("o", "tdfFuncOverload", {"dd"}).Max<double>("o"), 2.);
}

TEST(RDFDefineFunc, RVec)
{
   DeclareTestFunctions();
   ROOT::RDataFrame df(2);
   auto d = df.Define("v", [] { return ROOT::RVec<float>{1.f, 2.f}; }).Define("k", [] { return 10.f; });
   auto viaExpr = d.Define("w", "tdfFuncScaleRVec(v, k)");
   auto viaFunc = d.Define("w", "tdfFuncScaleRVec", {"v", "k"});
   auto maxExpr = viaExpr.Define("m", "float(w[0])").Max<float>("m");
   auto maxFunc = viaFunc.Define("m", "float(w[0])").Max<float>("m");

   EXPECT_EQ(*maxExpr, *maxFunc);
   EXPECT_FLOAT_EQ(*maxFunc, 10.f);
}

TEST(RDFDefineFunc, AliasInputAndNoArgs)
{
   DeclareTestFunctions();
   ROOT::RDataFrame df(3);
   auto d = df.Define("a", [] { return 1.5f; }).Alias("aa", "a");
   auto z = d.Define("z", "tdfFuncSum", {"aa", "a"});
   EXPECT_DOUBLE_EQ(*z.Mean<double>("z"), 3.);
   // no arguments: the function is called for each entry
   auto c = d.Define("c", "tdfFuncConst", {});
   EXPECT_DOUBLE_EQ(*c.Mean<double>("c"), 42.);
}

TEST(RDFDefineFunc, SeveralColumnsSameSignature)
{
   DeclareTestFunctions();
   ROOT::RDataFrame df(2);
   auto d = df.Define("a", [] { return 1.; }).Define("b", [] { return 2.; });
   auto z1 = d.Define("z1", "tdfFuncSum", {"a", "b"});
   auto z2 = z1.Define("z2", "tdfFuncSum", {"b", "a"});
   auto z3 = z2.Define("z3", "tdfFuncSum", {"z1", "z2"});
   EXPECT_DOUBLE_EQ(*z3.Max<double>("z1"), 3.);
   EXPECT_DOUBLE_EQ(*z3.Max<double>("z2"), 3.);
   EXPECT_DOUBLE_EQ(*z3.Max<double>("z3"), 6.);
   // the new column appears exactly once in the column list
   const auto names = z3.GetColumnNames();
   EXPECT_EQ(std::count(names.begin(), names.end(), std::string("z3")), 1);
}

TEST(RDFDefineFunc, ArgumentOrder)
{
   DeclareTestFunctions();
   ROOT::RDataFrame df(1);
   auto d = df.Define("a", [] { return 1.; }).Define("b", [] { return 2.; });
   EXPECT_DOUBLE_EQ(*d.Define("p", "tdfFuncPair", {"a", "b"}).Max<double>("p"), 12.);
   EXPECT_DOUBLE_EQ(*d.Define("p", "tdfFuncPair", {"b", "a"}).Max<double>("p"), 21.);
   EXPECT_DOUBLE_EQ(*d.Define("p", "tdfFuncPair(b, a)").Max<double>("p"), 21.);
}

TEST(RDFDefineFunc, UnknownFunctionFallsBackToJitting)
{
   DeclareTestFunctions();
   ROOT::RDataFrame df(1);
   auto d = df.Define("a", [] { return 1.; });
   // same error as Define("z", "tdfNoSuchFunction(a)")
   EXPECT_THROW(*d.Define("z", "tdfNoSuchFunction", {"a"}).Max<double>("z"), std::runtime_error);
}

TEST(RDFDefineFunc, InvalidFunctionName)
{
   DeclareTestFunctions();
   ROOT::RDataFrame df(1);
   auto d = df.Define("a", [] { return 1.; });
   EXPECT_THROW(d.Define("z", "tdfFuncSum(a, a)", {"a", "a"}), std::runtime_error);
}
