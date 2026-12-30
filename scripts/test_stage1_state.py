"""Run component and fail-closed experiment checks with an existing ns-3.40 build."""
from pathlib import Path
import tempfile
import os
import subprocess
import json
from stage1_eval import ROOT, BIN, build_all_cases, analyze_result

with tempfile.TemporaryDirectory(prefix="uet-state-") as d:
    tmp = Path(d)
    lib = str(ROOT / "build/lib")
    exe = tmp / "state"
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-O2", "-fno-access-control",
                    "-I"+str(ROOT/"build/include"), str(ROOT/"scripts/stage1_state_tests.cc"),
                    "-L"+lib, "-Wl,-rpath,"+lib, "-Wl,-rpath-link,"+lib, "-Wl,--no-as-needed",
                    *["-lns3.40-"+m for m in ("mtp","json-util","dcb","internet","traffic-control","network","core")],
                    "-o",str(exe)], cwd=tmp, check=True)
    subprocess.run([str(exe)], cwd=tmp, check=True)
    name, group, cfg = build_all_cases()[0]
    cfg["runtimeConfig"].update(stopTime="0.1002s",runningTime="0.0002s")
    result = tmp/"early.json"
    cfg["outputFile"]["resultFile"] = str(result)
    test = tmp/"config.json"
    test.write_text(json.dumps(cfg))
    subprocess.run([str(BIN),str(test)],cwd=ROOT,check=True)
    try:
        analyze_result(name,group,result)
    except ValueError as err:
        if "smoke failed 0/1" not in str(err):
            raise
        print("PASS 0/1 completion rejected")
    else:
        raise AssertionError("incomplete smoke accepted")

    doc = json.loads(result.read_text())
    altered = json.loads(json.dumps(cfg))
    altered["defaultConfig"]["UetL4Protocol"]["CreditRate"] = 0.5
    try:
        analyze_result(name, group, result, altered)
    except ValueError as err:
        if "configuration differs" not in str(err):
            raise
        print("PASS stale configuration rejected")
    else:
        raise AssertionError("stale configuration accepted")
    del doc["uetStatistics"]["summary"]["switchCsigMarkedPkts"]
    result.write_text(json.dumps(doc))
    try:
        analyze_result(name, group, result)
    except KeyError as err:
        if err.args[0] != "switchCsigMarkedPkts":
            raise
        print("PASS missing counter rejected")
    else:
        raise AssertionError("missing telemetry accepted")
