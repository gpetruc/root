import os
import unittest

import numba  # noqa: F401
import numpy as np
import ROOT
from rdf_filter_pyz_helper import TYPE_TO_SYMBOL, CreateData, filter_dict

# numba is not used directly, but tests can crash when ROOT is built with
# builtin_llvm=OFF and numba is not imported at the beginning


class PyFilterNumba(unittest.TestCase):
    """
    Testing Pythonized Filters of RDF with Numba-based Python callables.
    """

    def test_with_dtypes(self):
        """
        Tests the pythonized filter with all the tree datatypes and
        """
        CreateData()
        rdf = ROOT.RDataFrame("TestData", "./RDF_Filter_Pyz_TestData.root")
        test_cols = [str(c) for c in rdf.GetColumnNames()]
        for col_name in test_cols:
            func = filter_dict[TYPE_TO_SYMBOL[col_name]]  # filter function
            x = rdf.Mean(col_name).GetValue()
            if col_name == "Bool_t":
                x = True

            def filter_x(col: rdf.GetColumnType(col_name)) -> bool:
                return func(col, x)  # x is referenced from the enclosing scope

            filtered = rdf.Filter(filter_x, [col_name])
            res_root = filtered.AsNumpy()[col_name]
            if not isinstance(x, bool):
                filtered2 = rdf.Filter(f"{col_name} > {x}")
            else:
                if x:
                    filtered2 = rdf.Filter(f"{col_name} == true")
                else:
                    filtered2 = rdf.Filter(f"{col_name} == false")
            res_root2 = filtered2.AsNumpy()[col_name]
            self.assertTrue(np.array_equal(res_root, res_root2))

        os.remove("./RDF_Filter_Pyz_TestData.root")

    def test_numba_declare_extra_args(self):
        """
        Test a callable decorated with ROOT.Numba.Declare with extra_args.
        """
        rdf = ROOT.RDataFrame(5).Define("x", "(double) rdfentry_")

        @ROOT.Numba.Declare(["double", "double"], "bool")
        def x_greater_than_y(x, y):
            return x > y

        fil1 = rdf.Filter(x_greater_than_y, ["x"], extra_args={"y": 2})
        self.assertTrue(np.array_equal(fil1.AsNumpy()["x"], np.array([3, 4])))

if __name__ == "__main__":
    unittest.main()
