#!/usr/bin/env python3
"""Build small correctionlib files with a nominal corrector and up/down variations.

Writes /tmp/pt/corr.json (corrector named 'scale', for micro_rdf.py) and
/tmp/pt/corr2.json (corrector named 'nominal', for cmgrdf_case.py)."""
import correctionlib
from correctionlib.schemav2 import Correction, CorrectionSet, Formula  # type: ignore


def make_corr(name, sign):
    return Correction(
        name=name,
        version=1,
        inputs=[{"name": "pt", "type": "real"}, {"name": "eta", "type": "real"}],
        output={"name": "weight", "type": "real"},
        data=Formula(
            nodetype="formula",
            parser="TFormula",
            expression=f"1.0 + 0.001*x + 0.01*abs(y) + ({sign})",
            variables=["pt", "eta"],
        ),
    )


for fname, nominal in (("/tmp/pt/corr.json", "scale"), ("/tmp/pt/corr2.json", "nominal")):
    cs = CorrectionSet(schema_version=2, description="test",
                       corrections=[make_corr(nominal, 0.0), make_corr("pu:up", 0.05), make_corr("pu:down", -0.05)])
    with open(fname, "w") as f:
        f.write(cs.model_dump_json())
    assert set(correctionlib.CorrectionSet.from_file(fname).keys()) == {nominal, "pu:up", "pu:down"}
    print(f"wrote {fname}")
