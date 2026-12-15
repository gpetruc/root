import unittest

import numpy as np
import ROOT

# C++ type name, used as type annotation of the Python callables passed to Filter
DOUBLE = "double"


class PyFilter(unittest.TestCase):
    """
    Testing Pythonized Filters of RDF
    """
    def test_filter_overload1_a(self):
        """
        Test to verify the first overload (1.a) of filter
        Filter(callable, col_list, name)
        """
        rdf = ROOT.RDataFrame(5).Define("x", "(double) rdfentry_")

        def x_greater_than_2(x: DOUBLE) -> bool:
            return x > 2

        fil1 = rdf.Filter(x_greater_than_2, ["x"], "x is more than 2")
        self.assertTrue(np.array_equal(fil1.AsNumpy()["x"], np.array([3, 4])))


    def test_filter_overload1_b(self):
        """
        Test to verify the first overload (1.b) of filter
        Filter(callable, col_list)
        """
        rdf = ROOT.RDataFrame(5).Define("x", "(double) rdfentry_")

        def x_greater_than_2(x: DOUBLE) -> bool:
            return x > 2

        fil1 = rdf.Filter(x_greater_than_2, ["x"])
        self.assertTrue(np.array_equal(fil1.AsNumpy()["x"], np.array([3, 4])))


    def test_filter_overload1_c(self):
        """
        Test to verify the first overload (1.c) of filter
        Filter(callable)
        """
        rdf = ROOT.RDataFrame(5).Define("x", "(double) rdfentry_")

        def x_greater_than_2(x: DOUBLE) -> bool:
            return x > 2

        fil1 = rdf.Filter(x_greater_than_2)
        self.assertTrue(np.array_equal(fil1.AsNumpy()["x"], np.array([3, 4])))


    def test_filter_overload3(self):
        """
        Test to verify the third overload of filter
        Filter(callable, name)
        """
        rdf = ROOT.RDataFrame(5).Define("x", "(double) rdfentry_")

        def x_greater_than_2(x: DOUBLE) -> bool:
            return x > 2

        fil1 = rdf.Filter(x_greater_than_2, "x is greater than 2")
        self.assertTrue(np.array_equal(fil1.AsNumpy()["x"], np.array([3, 4])))


    def test_capture_from_scope(self):
        rdf = ROOT.RDataFrame(5).Define("x", "(double) rdfentry_")
        y = 2

        def x_greater_than_y(x: DOUBLE) -> bool:
            return x > y

        fil1 = rdf.Filter(x_greater_than_y, "x is greater than 2")
        self.assertTrue(np.array_equal(fil1.AsNumpy()["x"], np.array([3, 4])))


    def test_cpp_functor(self):
        """
        Test that a C++ functor can be passed as a callable argument of a
        Filter operation.
        """

        ROOT.gInterpreter.Declare(
            """
        struct MyFunctor
        {
            bool operator()(ULong64_t l) { return l == 0; };
        };
        """
        )
        f = ROOT.MyFunctor()

        rdf = ROOT.RDataFrame(5)
        c = rdf.Filter(f, ["rdfentry_"]).Count().GetValue()

        self.assertEqual(c, 1)


    def test_std_function(self):
        """
        Test that an std::function can be passed as a callable argument of a
        Filter operation.
        """

        ROOT.gInterpreter.Declare(
            """
        std::function<bool(ULong64_t)> myfun_std = [](ULong64_t l) { return l == 0; };
        """
        )

        rdf = ROOT.RDataFrame(5)
        c = rdf.Filter(ROOT.myfun_std, ["rdfentry_"]).Count().GetValue()

        self.assertEqual(c, 1)


    def test_cpp_free_function(self):
        """
        Test that a C++ free function can be passed as a callable argument of a
        Filter operation.
        """

        ROOT.gInterpreter.Declare(
            """
        bool myfun_free(ULong64_t l) { return l == 0; }
        """
        )

        rdf = ROOT.RDataFrame(5)
        c = rdf.Filter(ROOT.myfun_free, ["rdfentry_"]).Count().GetValue()

        self.assertEqual(c, 1)


    def test_cpp_free_function_overload(self):
        """
        Test that an overload of a C++ free function can be passed as a callable argument of a
        Filter operation with overloads.
        """

        ROOT.gInterpreter.Declare(
            """
        bool myfun_overload(ULong64_t l) { return l == 0; }
        bool myfun_overload(int l) { return true; }
        """
        )

        rdf = ROOT.RDataFrame(5)
        c = rdf.Filter(ROOT.myfun_overload, ["rdfentry_"]).Count().GetValue()

        self.assertEqual(c, 1)


    def test_cpp_free_function_template(self):
        """
        Test that a C++ free function template can be passed as a callable argument of a
        Filter operation.
        """

        ROOT.gInterpreter.Declare(
            """
        template <typename T>
        bool myfun_t(T l) { return l == 0; }
        """
        )

        rdf2 = ROOT.RDataFrame(5)
        c = rdf2.Define("x", "(int) rdfentry_").Filter(ROOT.myfun_t[int], ["x"]).Count().GetValue()

        self.assertEqual(c, 1)


    def test_cpp_overload_order(self):
        """
        Test that the selection among overloads of a C++ free function does not
        depend on the order in which the overloads were declared.
        """

        ROOT.gInterpreter.Declare(
            """
        bool myfun_orderA(float x) { return true; }
        bool myfun_orderA(int x) { return false; }
        bool myfun_orderB(int x) { return false; }
        bool myfun_orderB(float x) { return true; }
        """
        )

        rdf = ROOT.RDataFrame(5).Define("x", "(float) rdfentry_")
        for name in ("myfun_orderA", "myfun_orderB"):
            func = getattr(ROOT, name)
            # The float overload must be selected for a float argument...
            self.assertTrue(func.__overload__(("float",))(1.0))
            self.assertTrue(func.__overload__(("Float_t",))(1.0))
            # ... and the int one for an int argument
            self.assertFalse(func.__overload__(("int",))(1))
            # and the same must hold through a Filter with a float column
            c = rdf.Filter(func, ["x"]).Count().GetValue()
            self.assertEqual(c, 5)

    def test_cpp_overload_template_multiargs(self):
        """
        Test a function template with more than one template parameter.
        """

        ROOT.gInterpreter.Declare(
            """
        template <typename T, typename U>
        bool myfun_tmulti(T x, U y) { return x > y; }
        """
        )

        rdf = ROOT.RDataFrame(5).Define("x", "(float) rdfentry_").Define("y", "(int) (4 - rdfentry_)")
        func = ROOT.myfun_tmulti["float,int"]
        c = rdf.Filter(func, ["x", "y"]).Count().GetValue()
        self.assertEqual(c, 2)  # entries 3 and 4, where x > 4-x

    def test_cpp_overload_comma_type(self):
        """
        Test overloads of a function taking a std::pair<float,float>: the comma
        in the type name must not be mistaken for an argument separator.
        """

        ROOT.gInterpreter.Declare(
            """
            #include <utility>
        bool myfun_pair(std::pair<int, int> p) { return false; }
        bool myfun_pair(std::pair<float, float> p) { return p.first + p.second > 2; }
        """
        )

        rdf = ROOT.RDataFrame(5).Define("p", "std::make_pair((float) rdfentry_, (float) rdfentry_)")
        self.assertEqual(rdf.GetColumnType("p"), "pair<float,float>")
        c = rdf.Filter(ROOT.myfun_pair, ["p"]).Count().GetValue()
        self.assertEqual(c, 3)  # entries 2, 3 and 4, where 2*i > 2

    def test_cpp_overload_ambiguous(self):
        """
        Test that an overload choice which would be ambiguous for a C++ compiler
        (f(T) vs f(const T&) called with a T) raises an error rather than
        silently picking one of the two.
        """

        ROOT.gInterpreter.Declare(
            """
            #include <ROOT/RVec.hxx>
        bool myfun_amb(ROOT::RVecF x) { return true; }
        bool myfun_amb(const ROOT::VecOps::RVec<float> &x) { return false; }
        """
        )

        rdf = ROOT.RDataFrame(5).Define("x", "ROOT::RVecF(rdfentry_, float(rdfentry_))")
        with self.assertRaises(LookupError):
            rdf.Filter(ROOT.myfun_amb, ["x"])


if __name__ == "__main__":
    unittest.main()
