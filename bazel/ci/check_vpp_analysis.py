#!/usr/bin/env python3
"""Check VPP source/macro selection in a package-rooted aquery (not a build)."""

import argparse
import json
from pathlib import Path
import re
import sys

from check_source_reachability import primary_source


DISPATCH_SOURCES = {
    "vslib/VirtualSwitchSaiInterface.cpp",
    "vslib/VirtualSwitchSaiInterfaceFdb.cpp",
}


def expected_sources(makefile):
    match = re.search(
        r"if USE_VPP\s*\n\s*libSaiVS_a_SOURCES\s*\+=\s*\\(.*?)\nendif",
        makefile,
        re.S,
    )
    if not match:
        raise ValueError("USE_VPP source block missing in vslib/Makefile.am")
    sources = set("vslib/" + src for src in re.findall(r"vpp/\S+\.(?:cpp|c)\b", match.group(1)))
    if not sources:
        raise ValueError("USE_VPP source block is empty")
    return sources


def verify(graph, makefile):
    expected_vpp = expected_sources(makefile)
    compiled_vpp = set()
    compiled_dispatch = set()
    for action in graph.get("actions", []):
        if action.get("mnemonic") != "CppCompile":
            continue
        src = primary_source(action)
        if src.startswith("vslib/vpp/"):
            compiled_vpp.add(src)
        elif src in DISPATCH_SOURCES:
            compiled_dispatch.add(src)
        else:
            continue
        # Make applies USE_VPP to C++ TUs, not the vppxlate C sources.
        if src.endswith(".cpp") and "-DUSE_VPP" not in action["arguments"]:
            raise ValueError(f"Missing -DUSE_VPP for {src}")
    missing = sorted(expected_vpp - compiled_vpp)
    extra = sorted(compiled_vpp - expected_vpp)
    if missing or extra:
        raise ValueError(f"VPP source mismatch: missing={missing}, extra={extra}")
    missing_dispatch = sorted(DISPATCH_SOURCES - compiled_dispatch)
    if missing_dispatch:
        raise ValueError(f"Missing VPP dispatch sources: {missing_dispatch}")
    return len(compiled_vpp)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--actions", type=Path, required=True)
    parser.add_argument("--makefile", type=Path, required=True)
    args = parser.parse_args()
    try:
        count = verify(json.loads(args.actions.read_text()), args.makefile.read_text())
    except (OSError, ValueError) as error:
        print(error, file=sys.stderr)
        return 1
    print(f"Verified {count} VPP sources and both dispatch macros in package-rooted analysis; no VPP build/runtime proof.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
