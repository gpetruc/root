#include <ROOT/RDataFrame.hxx>
#include <ROOT/RDF/RSampleInfo.hxx>
#include <ROOT/RTrivialDS.hxx>
#include <ROOT/RVec.hxx>
#include <TTree.h>

#include <gtest/gtest.h>

#include <memory>

TEST(Redefine, NoJitting)
{
   auto df = ROOT::RDataFrame(1).Define("x", [] { return 1; });
   auto r = df.Redefine("x", [] { return 42; }).Max<int>("x");
   EXPECT_EQ(*r, 42);
}

TEST(Redefine, Jitting)
{
   auto df = ROOT::RDataFrame(1).Define("x", [] { return 1; }).Define("y", "1");
   // Jitted redefine for a non-jitted Define
   auto rx = df.Redefine("x", "42").Max<int>("x");
   // Jitted redefine for a jitted Define
   auto ry = df.Redefine("y", "42").Max<int>("y");

   EXPECT_EQ(*rx, 42);
   EXPECT_EQ(*ry, 42);
}

TEST(Redefine, Branch)
{
   TTree t("t", "t");
   int x = 1;
   t.Branch("x", &x);
   t.Fill();
   auto df = ROOT::RDataFrame(t);
   auto r = df.Redefine("x", [] { return 42; }).Max<int>("x");
   EXPECT_EQ(*r, 42);
}

TEST(Redefine, DataSourceColumn)
{
   ROOT::RDataFrame df(std::make_unique<ROOT::RDF::RTrivialDS>(1));
   auto r = df.Redefine("col0", [] { return 42; }).Max<int>("col0");
   EXPECT_EQ(*r, 42);
}

TEST(Redefine, Alias)
{
   // Redefining an alias shadows it with a definition of the same name from that node on
   auto df = ROOT::RDataFrame(10).Define("x", [] { return 1; }).Alias("pt", "x");

   auto dfTyped = df.Redefine("pt", [] { return 42.; });
   EXPECT_EQ(*dfTyped.Max<double>("pt"), 42.);        // the new definition is used
   EXPECT_EQ(*dfTyped.Max<int>("x"), 1);              // the aliased column is untouched
   EXPECT_EQ(*df.Max<int>("pt"), 1);                  // upstream nodes still see the alias
   EXPECT_EQ(dfTyped.GetColumnType("pt"), "double"); // the name now has the type of the Redefine

   // jitted Redefine of an alias
   auto dfJitted = df.Redefine("pt", "42.");
   EXPECT_EQ(*dfJitted.Max<double>("pt"), 42.);

   // the old value of the column, i.e. the value of the aliased column, can be used as input
   auto dfOldTyped = df.Redefine("pt", [](int oldPt) { return oldPt + 41.; }, {"pt"});
   EXPECT_EQ(*dfOldTyped.Max<double>("pt"), 42.);
   auto dfOldJitted = df.Redefine("pt", "pt + 41.");
   EXPECT_EQ(*dfOldJitted.Max<double>("pt"), 42.);
}

TEST(Redefine, AliasChain)
{
   auto df = ROOT::RDataFrame(10).Define("x", [] { return 1; }).Alias("y", "x").Alias("z", "y");
   auto df2 = df.Redefine("z", "x * 42");
   EXPECT_EQ(*df2.Max<int>("z"), 42);

   // aliases registered after the Redefine point to the new definition
   EXPECT_EQ(*df2.Alias("w", "z").Max<int>("w"), 42);

   // a further Redefine can use the previous Redefine as the old value
   EXPECT_EQ(*df2.Redefine("z", "z + 1").Max<int>("z"), 43);
}

TEST(Redefine, AliasPerSample)
{
   auto df = ROOT::RDataFrame(10).Define("x", [] { return 1; }).Alias("pt", "x");
   auto df2 = df.RedefinePerSample("pt", [](unsigned int, const ROOT::RDF::RSampleInfo &) { return 42; });
   EXPECT_EQ(*df2.Max<int>("pt"), 42);
   EXPECT_EQ(*df.Max<int>("pt"), 1);
}

TEST(Redefine, AliasOfVariedColumn)
{
   // Redefine is not supported on columns that depend on systematic variations, aliases included
   auto vary = [] { return ROOT::RVecI{-1, 2}; };
   auto df = ROOT::RDataFrame(10).Define("x", [] { return 1; }).Alias("pt", "x");

   // the aliased column carries variations
   auto dfVariedTarget = df.Vary("x", vary, {}, {"down", "up"});
   EXPECT_THROW(dfVariedTarget.Redefine("pt", [] { return 42; }), std::runtime_error);

   // the alias itself carries variations
   auto dfVariedAlias = df.Vary("pt", vary, {}, {"down", "up"});
   EXPECT_THROW(dfVariedAlias.Redefine("pt", [] { return 42; }), std::runtime_error);
   EXPECT_THROW(dfVariedAlias.Redefine("pt", "42"), std::runtime_error);
}

TEST(Redefine, InternalAlias)
{
   // the internal aliases (e.g. tdfentry_) are bookkeeping of the computation graph and cannot be redefined
   auto df = ROOT::RDataFrame(10);
   EXPECT_THROW(df.Redefine("tdfentry_", [] { return 0UL; }), std::runtime_error);
}

TEST(Redefine, Twice)
{
   auto df = ROOT::RDataFrame(1).Define("x", [] { return 0; }).Redefine("x", [] { return 1; }).Redefine("x", [] {
      return 42;
   });
   auto r = df.Max<int>("x");
   EXPECT_EQ(*r, 42);
}

TEST(Redefine, Slot)
{
   auto df = ROOT::RDataFrame(1).Define("x", [] { return 0; }).RedefineSlot("x", [](unsigned int) { return 42; });
   auto r = df.Max<int>("x");
   EXPECT_EQ(*r, 42);
}

TEST(Redefine, SlotEntry)
{
   auto df = ROOT::RDataFrame(1).Define("x", [] { return 0; }).RedefineSlotEntry("x", [](unsigned int, ULong64_t) {
      return 42;
   });
   auto r = df.Max<int>("x");
   EXPECT_EQ(*r, 42);
}

TEST(Redefine, Parallel)
{
   auto df = ROOT::RDataFrame(1).Define("x", [] { return 1; });
   auto r1 = df.Redefine("x", [] { return 42; }).Max<int>("x");
   auto r2 = df.Redefine("x", [] { return 84; }).Max<int>("x");
   EXPECT_EQ(*r1, 42);
   EXPECT_EQ(*r2, 84);
}

TEST(Redefine, AliasOnRedefine)
{
   auto df = ROOT::RDataFrame(1).Define("x", [] { return 0; }).Redefine("x", [] { return 42; }).Alias("y", "x");
   auto r = df.Max<int>("y");
   EXPECT_EQ(*r, 42);
}

TEST(Redefine, GetColumnType)
{
   auto df = ROOT::RDataFrame(1).Define("x", [] { return 'c'; }).Redefine("x", [] { return 42; });
   EXPECT_EQ(df.GetColumnType("x"), "int");
}

TEST(Redefine, GetColumnTypeOfRedefinedBranch)
{
   TTree t("t", "t");
   int x = 1;
   t.Branch("x", &x);
   t.Fill();
   auto df = ROOT::RDataFrame(t).Redefine("x", [] { return 'c'; });
   EXPECT_EQ(df.GetColumnType("x"), "char");
}

TEST(Redefine, OriginalBranchAsInput)
{
   TTree t("t", "t");
   int x = 1;
   t.Branch("x", &x);
   t.Fill();
   auto r = ROOT::RDataFrame(t).Redefine("x", [](int _x) { return _x * 42; }, {"x"}).Max<int>("x");
   EXPECT_EQ(*r, 42);
}

TEST(Redefine, OriginalBranchAsInputJitted)
{
   TTree t("t", "t");
   int x = 1;
   t.Branch("x", &x);
   t.Fill();
   auto r = ROOT::RDataFrame(t).Redefine("x", "x*42").Max<int>("x");
   EXPECT_EQ(*r, 42);
}

TEST(Redefine, OriginalDefineAsInput)
{
   auto r = ROOT::RDataFrame(1)
               .Define("x", [] (ULong64_t e) { return int(e + 1); }, {"rdfentry_"})
               .Redefine("x", [](int x) { return x * 42; }, {"x"})
               .Max<int>("x");
   EXPECT_EQ(*r, 42);
}

TEST(Redefine, OriginalDefineAsInputJitted)
{
   auto r = ROOT::RDataFrame(1)
               .Define("x", [] { return 1; })
               .Redefine("x", "x*42")
               .Max<int>("x");
   EXPECT_EQ(*r, 42);
}

TEST(Redefine, ErrorOnNonExistingColumn)
{
   auto df = ROOT::RDataFrame(1);
   EXPECT_THROW(df.Redefine("x", [](int x) { return x * 42; }, {"x"}), std::runtime_error);
   EXPECT_THROW(df.Redefine("x", "42"), std::runtime_error);
}

TEST(Redefine, CopyExpression)
{
   // Redefine with an expression that is just the name of another column copies it
   // (compiled, no jitting), with the type and values of the source column
   auto df = ROOT::RDataFrame(10).Define("x", [] { return 1; }).Define("y", [] { return 2.; });
   auto d1 = df.Redefine("x", "y");
   EXPECT_EQ(*d1.Max<double>("x"), 2.); // the type can change, like for any Redefine
   EXPECT_EQ(*d1.Max<double>("y"), 2.); // the source column is untouched

   // the source can be an alias, and spaces around the name are fine
   auto d2 = df.Alias("z", "y").Redefine("x", " z ");
   EXPECT_EQ(*d2.Max<double>("x"), 2.);
   EXPECT_EQ(d2.GetColumnType("x"), "double");

   // self-copy: the old value of the column is preserved by the Redefine
   auto d3 = df.Redefine("x", "x");
   EXPECT_EQ(*d3.Max<int>("x"), 1);
}
