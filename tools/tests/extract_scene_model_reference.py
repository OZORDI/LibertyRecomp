#!/usr/bin/env python3
"""Extract the authoritative PPC bodies for the native traversal differential test."""

import argparse
from pathlib import Path

parser = argparse.ArgumentParser()
parser.add_argument("--generated", type=Path, required=True)
parser.add_argument("--output", type=Path, required=True)
args = parser.parse_args()

functions = {
    "gta4_recomp.4.cpp": [("sub_821BB2D0", "ReferenceSceneList"), ("sub_821BB6D8", "ReferenceEntity")],
    "gta4_recomp.5.cpp": [("sub_821DC030", "ReferenceBucket"), ("sub_821E0500", "ReferenceVisibility")],
    "gta4_recomp.6.cpp": [("sub_821FC870", "ReferenceSchedule")],
    "gta4_recomp.7.cpp": [("sub_8222DFE0", "ReferencePreparePhases"), ("sub_8222E338", "ReferenceEmitPhases")],
    "gta4_recomp.13.cpp": [("sub_822CF300", "ReferenceFullscreen")],
    "gta4_recomp.18.cpp": [("sub_8235E030", "ReferenceDrawScenePrepare")],
    "gta4_recomp.27.cpp": [("sub_8244E688", "ReferenceBasePhase")],
    "gta4_recomp.32.cpp": [("sub_824F50F0", "ReferenceDeferredBegin")],
    "gta4_recomp.81.cpp": [("sub_82A45F68","sub_82A45F68")],
    "gta4_recomp.80.cpp": [("sub_82A3E910", "ReferenceTileBegin")],
    "gta4_recomp.46.cpp": [("sub_8267D340", "ReferenceGBufferPhase"), ("sub_8267D528", "ReferenceGBufferDispatch")],
    "gta4_recomp.65.cpp": [("sub_828BF120","ReferenceFullClear"), ("sub_828BF930","ReferenceRectangleClear"),("sub_828CD4B8","sub_828CD4B8"), ("sub_828C2290","sub_828C2290"),("sub_828CC298", "ReferenceFilteredDrawable"), ("sub_828C4338", "ReferenceModel"),
                           ("sub_828C4578", "ReferencePosedModel")],
    "gta4_recomp.66.cpp": [("sub_828DA540","ReferenceTargetResolve"), ("sub_828E57B0", "ReferenceSkin"), ("sub_828D41A8", "ReferenceDrawable"),
                           ("sub_828D4268", "ReferencePosedDrawable")],
    "gta4_recomp.78.cpp": [(name, name) for name in
                           ("__savegprlr_27", "__restgprlr_27", "__savefpr_22", "__restfpr_22", "__savegprlr_22", "__restgprlr_22", "__savegprlr_28", "__restgprlr_28", "__savegprlr_21", "__restgprlr_21", "__savegprlr_26", "__restgprlr_26", "__savegprlr_25", "__restgprlr_25", "__savegprlr_15", "__restgprlr_15", "__savegprlr_29", "__restgprlr_29", "__savegprlr_16", "__restgprlr_16", "__savegprlr_18", "__restgprlr_18",
                            "__savegprlr_23", "__restgprlr_23", "__savegprlr_24", "__restgprlr_24")],
}
bodies = ["// Test-only extraction from the current authoritative generated PPC.\n"]
for filename, symbols in functions.items():
    source = (args.generated / filename).read_text()
    for symbol, test_name in symbols:
        marker = f"DEFINE_REX_FUNC({symbol}) {{"
        if source.count(marker) != 1:
            raise SystemExit(f"expected exactly one {symbol} in {filename}")
        start = source.index(marker)
        end = source.find("\n}\n", start + len(marker))
        if end < 0:
            raise SystemExit(f"missing function end for {symbol}")
        body = source[start:end + len("\n}\n")]
        bodies.append(body.replace(marker, f"DEFINE_REX_FUNC({test_name}) {{", 1))

args.output.parent.mkdir(parents=True, exist_ok=True)
args.output.write_text("\n".join(bodies))
