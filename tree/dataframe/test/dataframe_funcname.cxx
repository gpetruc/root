#include <ROOT/RDataFrame.hxx>
#include <ROOT/RDFHelpers.hxx>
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
   gInterpreter->Declare("bool tdfPass(double v, double cut) { return v < cut; }");
   gInterpreter->Declare("ROOT::RVec<float> tdfFuncVary(float x) { return {x * 0.9f, x * 1.1f}; }");
   gInterpreter->Declare("ROOT::RVec<ROOT::RVec<float>> tdfFuncVary2D(float x, float y) "
                        "{ return {{x * 0.9f, x * 1.1f}, {y * 0.9f, y * 1.1f}}; }");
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

TEST(RDFDefineFunc, RedefineFuncName)
{
   DeclareTestFunctions();
   ROOT::RDataFrame df(3);
   auto d = df.Define("a", [] { return 1.; }).Define("b", [] { return 2.; });
   // the old value of the column is usable as an argument, like in Redefine(name, expression)
   auto r1 = d.Redefine("a", "tdfFuncSum", {"a", "b"});
   EXPECT_DOUBLE_EQ(*r1.Max<double>("a"), 3.);
   EXPECT_DOUBLE_EQ(*d.Max<double>("a"), 1.); // upstream node untouched
   // the column type can change (float -> double here)
   auto d2 = d.Define("c", [] { return 1.5f; });
   auto r2 = d2.Redefine("c", "tdfFuncSum", {"c", "b"});
   EXPECT_EQ(r2.GetColumnType("c"), std::string("double"));
   EXPECT_DOUBLE_EQ(*r2.Max<double>("c"), 3.5);
   // equivalence with the string form
   auto viaExpr = d.Redefine("a", "tdfFuncSum(a, b)");
   auto viaFunc = d.Redefine("a", "tdfFuncSum", {"a", "b"});
   EXPECT_EQ(*viaExpr.Max<double>("a"), *viaFunc.Max<double>("a"));
   // redefining a column that does not exist fails like the string form
   EXPECT_THROW(d.Redefine("nope", "tdfFuncSum", {"a", "b"}), std::runtime_error);
}

TEST(RDFDefineFunc, FilterFuncName)
{
   DeclareTestFunctions();
   ROOT::RDataFrame df(10);
   auto d = df.Define("e", [](ULong64_t e) { return double(e); }, {"rdfentry_"}).Define("cut", [] { return 5.; });
   // NOTE: the 3-argument form is required: Filter("f", {"a"}) is ambiguous with Filter(expression, name)
   auto viaExpr = d.Filter("tdfPass(e, cut)");
   auto viaFunc = d.Filter("tdfPass", {"e", "cut"}, "");
   EXPECT_EQ(*viaExpr.Count(), 5u);
   EXPECT_EQ(*viaFunc.Count(), 5u);
   // named filter, name in the same position as in Filter(expression, name)
   auto named = d.Filter("tdfPass", {"e", "cut"}, "mycut");
   EXPECT_EQ(*named.Count(), 5u);
   const auto rep = *named.Report();
   EXPECT_NE(rep.begin(), rep.end());
   EXPECT_EQ(rep.begin()->GetName(), std::string("mycut"));
   EXPECT_EQ(rep.begin()->GetAll(), 10u);
   EXPECT_EQ(rep.begin()->GetPass(), 5u);
   // a function that does not return bool fails like Filter("tdfFuncSum(e, cut)")
   EXPECT_THROW(d.Filter("tdfFuncSum", {"e", "cut"}, ""), std::runtime_error);
   EXPECT_THROW(d.Filter("tdfPass(e, cut)", {"e", "cut"}, ""), std::runtime_error); // not a function name
}

TEST(RDFDefineFunc, VaryFuncName)
{
   using namespace ROOT::RDF::Experimental;
   DeclareTestFunctions();
   ROOT::RDataFrame df(4);
   auto d = df.Define("x", [](ULong64_t e) { return 10.f + e; }, {"rdfentry_"});
   auto viaExpr = d.Vary("x", "tdfFuncVary(x)", {"down", "up"}, "xsyst");
   auto viaFunc = d.Vary("x", "tdfFuncVary", {"x"}, {"down", "up"}, "xsyst");

   auto h = VariationsFor(viaFunc.Max<float>("x"));
   EXPECT_FLOAT_EQ(h["nominal"], 13.f);
   EXPECT_FLOAT_EQ(h["xsyst:down"], 13.f * 0.9f);
   EXPECT_FLOAT_EQ(h["xsyst:up"], 13.f * 1.1f);
   // same values as the string-expression form
   auto hExpr = VariationsFor(viaExpr.Max<float>("x"));
   EXPECT_FLOAT_EQ(hExpr["xsyst:down"], h["xsyst:down"]);
   EXPECT_FLOAT_EQ(hExpr["xsyst:up"], h["xsyst:up"]);
   // auto-generated tags
   auto hNum = VariationsFor(d.Vary("x", "tdfFuncVary", {"x"}, 2).Max<float>("x"));
   EXPECT_FLOAT_EQ(hNum["x:0"], 13.f * 0.9f);
   EXPECT_FLOAT_EQ(hNum["x:1"], 13.f * 1.1f);

   // multiple columns varied in lockstep
   auto d2 = d.Define("y", [] { return 1.f; });
   auto viaExpr2 = d2.Vary({"x", "y"}, "tdfFuncVary2D(x, y)", {"down", "up"}, "xysyst");
   auto viaFunc2 = d2.Vary({"x", "y"}, "tdfFuncVary2D", {"x", "y"}, {"down", "up"}, "xysyst");
   auto h2 = VariationsFor(viaFunc2.Max<float>("y"));
   auto h2Expr = VariationsFor(viaExpr2.Max<float>("y"));
   EXPECT_FLOAT_EQ(h2["xysyst:down"], 1.f * 0.9f);
   EXPECT_FLOAT_EQ(h2["xysyst:up"], 1.f * 1.1f);
   EXPECT_FLOAT_EQ(h2Expr["xysyst:down"], h2["xysyst:down"]);

   // a function that does not return an RVec fails like the string form
   EXPECT_THROW(d.Vary("x", "tdfFuncSum", {"x", "x"}, {"down", "up"}, "bad"), std::runtime_error);
   // expressions are rejected by this overload
   EXPECT_THROW(d.Vary("x", "tdfFuncVary(x)", {"x"}, {"down", "up"}, "bad"), std::runtime_error);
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
