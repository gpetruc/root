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
        std::function<bool(ULong64_t)> myfun = [](ULong64_t l) { return l == 0; };
        """
        )

        rdf = ROOT.RDataFrame(5)
        c = rdf.Filter(ROOT.myfun, ["rdfentry_"]).Count().GetValue()

        self.assertEqual(c, 1)


    def test_cpp_free_function(self):
        """
        Test that a C++ free function can be passed as a callable argument of a
        Filter operation.
        """

        ROOT.gInterpreter.Declare(
            """
        bool myfun(ULong64_t l) { return l == 0; }
        """
        )

        rdf = ROOT.RDataFrame(5)
        c = rdf.Filter(ROOT.myfun, ["rdfentry_"]).Count().GetValue()

        self.assertEqual(c, 1)


    def test_cpp_free_function_overload(self):
        """
        Test that an overload of a C++ free function can be passed as a callable argument of a
        Filter operation with overloads.
        """

        ROOT.gInterpreter.Declare(
            """
        bool myfun(ULong64_t l) { return l == 0; }
        bool myfun(int l) { return true; }
        """
        )

        rdf = ROOT.RDataFrame(5)
        c = rdf.Filter(ROOT.myfun, ["rdfentry_"]).Count().GetValue()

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

if __name__ == "__main__":
    unittest.main()
