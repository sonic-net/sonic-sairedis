"""Offline controls for VPP analysis; synthetic actions never establish a build."""

import copy
from pathlib import Path
import unittest

from check_vpp_analysis import DISPATCH_SOURCES, expected_sources, verify


ROOT = Path(__file__).resolve().parents[2]
MAKEFILE = ROOT / "vslib/Makefile.am"


class VppAnalysisTest(unittest.TestCase):
    def setUp(self):
        self.makefile = MAKEFILE.read_text()
        self.sources = expected_sources(self.makefile)
        self.graph = {"actions": [
            {"mnemonic": "CppCompile", "arguments": ["g++", "-c", src] +
             (["-DUSE_VPP"] if src.endswith(".cpp") else [])}
            for src in sorted(self.sources | DISPATCH_SOURCES)
        ]}

    def test_current_make_inventory(self):
        self.assertEqual(verify(self.graph, self.makefile), 33)

    def test_assignment_whitespace(self):
        for assignment in ("libSaiVS_a_SOURCES+=\\", "libSaiVS_a_SOURCES += \\",
                           "libSaiVS_a_SOURCES\t+=\t\\"):
            with self.subTest(assignment=assignment):
                text = self.makefile.replace("libSaiVS_a_SOURCES +=\\", assignment)
                self.assertNotEqual(text, self.makefile)
                self.assertEqual(verify(self.graph, text), 33)

    def test_missing_and_empty_make_block(self):
        for text in ("", "if USE_VPP\nlibSaiVS_a_SOURCES +=\\\nendif"):
            with self.subTest(text=text), self.assertRaises(ValueError):
                verify(self.graph, text)

    def test_each_missing_source_or_dispatch_is_rejected(self):
        for action in self.graph["actions"]:
            with self.subTest(source=action["arguments"][2]):
                graph = {"actions": [item for item in self.graph["actions"] if item != action]}
                with self.assertRaises(ValueError):
                    verify(graph, self.makefile)

    def test_each_missing_cpp_macro_is_rejected(self):
        for index, action in enumerate(self.graph["actions"]):
            if not action["arguments"][2].endswith(".cpp"):
                continue
            with self.subTest(source=action["arguments"][2]):
                graph = copy.deepcopy(self.graph)
                graph["actions"][index]["arguments"].remove("-DUSE_VPP")
                with self.assertRaisesRegex(ValueError, "Missing -DUSE_VPP"):
                    verify(graph, self.makefile)

    def test_empty_reachable_closure_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "VPP source mismatch"):
            verify({"actions": []}, self.makefile)

    def test_extra_vpp_source_is_rejected(self):
        self.graph["actions"].append({"mnemonic": "CppCompile", "arguments": [
            "g++", "-DUSE_VPP", "-c", "vslib/vpp/Unexpected.cpp"]})
        with self.assertRaisesRegex(ValueError, "VPP source mismatch"):
            verify(self.graph, self.makefile)

    def test_noncompile_actions_cannot_supply_coverage(self):
        for action in self.graph["actions"]:
            action["mnemonic"] = "Other"
        with self.assertRaises(ValueError):
            verify(self.graph, self.makefile)

    def test_bad_duplicate_compile_cannot_hide_behind_good_one(self):
        action = copy.deepcopy(self.graph["actions"][0])
        action["arguments"].remove("-DUSE_VPP")
        self.graph["actions"].append(action)
        with self.assertRaisesRegex(ValueError, "Missing -DUSE_VPP"):
            verify(self.graph, self.makefile)

    def test_ci_queries_package_roots_not_standalone_archives(self):
        workflow = (ROOT / ".github/workflows/bazel.yml").read_text()
        step = workflow.split("- name: Verify VPP Bazel analysis and source selection\n", 1)[1].split("\n      - name:", 1)[0]
        self.assertIn('mnemonic("CppCompile", deps(set(//:runtime_packages.json //syncd:syncd_pkg.debug_symbols)))', step)
        self.assertNotIn("//vslib:saivs.a", step)
        self.assertNotIn("//vslib:vpp_c", step)
        self.assertIn("python3 bazel/ci/check_vpp_analysis.py", step)


if __name__ == "__main__":
    unittest.main()
