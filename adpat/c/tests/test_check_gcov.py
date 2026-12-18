"""The gcov branch-coverage gate accepts the floors and refuses everything
else: a low file, a missing file, a duplicated file, a malformed report.

Authored by Pedro Anisio de Luna e Silva (pedroanisio@faz.ai), 2026-09-12.
"""

import importlib.util
import io
import json
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path

HERE = Path(__file__).resolve().parent
SPEC = importlib.util.spec_from_file_location("check_gcov", HERE.parent / "check-gcov.py")
check_gcov = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
SPEC.loader.exec_module(check_gcov)


MODEL_SECTIONS = (
    "adapt_constants.h", "adapt_states.h", "adapt_coder.h", "adapt_tables.h", "adapt_model_state.h",
    "adapt_model_byte.h", "adapt_model_bit.h", "adapt_model_new.h", "adapt_blocks.h", "adapt_crc32.h", "adapt_split.h",
)


def model_files(header: tuple[int, int]) -> dict[str, tuple[int, int]]:
    """The ten sections of adapt_model.h as a library unit reports them:
    the per-bit section carries `header`, the others no branches."""
    return {name: header if name == "adapt_model_bit.h" else (0, 0) for name in MODEL_SECTIONS}


def report(files: dict[str, tuple[int, int]], version: str = "1") -> dict:
    """A gcov JSON report for one unit: each file with `count` branches,
    `covered` of them taken."""
    return {
        "format_version": version,
        "gcc_version": "13.3.0",
        "files": [
            {
                "file": name,
                "functions": [],
                "lines": [
                    {
                        "line_number": 1,
                        "count": 1,
                        "branches": [
                            {
                                "count": 1 if i < covered else 0,
                                "throw": False,
                                "fallthrough": False,
                            }
                            for i in range(count)
                        ],
                    }
                ],
            }
            for name, (covered, count) in files.items()
        ],
    }


def units(
    decode: tuple[int, int],
    encode: tuple[int, int],
    cli: tuple[int, int],
    header: tuple[int, int] = (9, 10),
    archive: tuple[int, int] = (10, 10),
    fs: tuple[int, int] = (0, 0),
    folder: tuple[int, int] = (0, 0),
):
    """The six unit reports the gate reads: the model's sections appear in
    both library units that inline them, as gcov reports an inlined header; the
    archive unit stands alone. The command line's three units come last:
    cadapt.c, then the folder side cadapt_folder.c and the filesystem layer
    cadapt_fs.c (no branches unless given, so `cli` alone sets the command
    line's figure)."""
    return [
        report({"adapt_decode.c": decode, **model_files(header), "adapt_adaptive.h": (0, 0), "adapt_bmp.h": (0, 0),
                "adapt_text.h": (0, 0)}),
        report({"adapt_encode.c": encode, **model_files(header), "adapt_adaptive.h": (0, 0), "adapt_bmp.h": (0, 0),
                "adapt_text.h": (0, 0)}),
        report({"adapt_archive.c": archive}),
        report({"cadapt.c": cli}),
        report({"cadapt_folder.c": folder}),
        report({"cadapt_fs.c": fs}),
    ]


class GateTest(unittest.TestCase):
    def test_make_reruns_gate_tests_after_a_success_marker(self) -> None:
        build = Path(self.dir.name) / "build"
        marker = build / "runs" / "gcov-tests"
        marker.parent.mkdir(parents=True)
        marker.touch()
        for changed in (None, "check-gcov.py", "tests/test_check_gcov.py"):
            with self.subTest(changed=changed):
                command = ["make", "-n", f"BUILD={build}", str(marker)]
                if changed is not None:
                    command += ["-W", changed]
                run = subprocess.run(command, cwd=HERE.parent, capture_output=True, text=True, check=True)
                self.assertIn("tests/test_check_gcov.py", run.stdout)

    def test_new_algorithm_headers_are_required_and_counted(self) -> None:
        for header in ("adapt_adaptive.h", "adapt_bmp.h", "adapt_text.h", *MODEL_SECTIONS):
            evidence = units((50, 50), (50, 50), (90, 100))
            for unit in evidence:
                unit["files"] = [entry for entry in unit["files"] if entry["file"] != header]
            code, _, error = self.run_gate(*self.write_units(evidence))
            self.assertEqual(code, 1)
            self.assertIn(header, error)
            evidence[0]["files"].extend(report({header: (0, 200)})["files"])
            code, output, _ = self.run_gate(*self.write_units(evidence))
            self.assertEqual(code, 1)
            self.assertIn("LOW library", output)

    def setUp(self) -> None:
        self.dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.dir.cleanup)

    def write(self, name: str, content: object) -> str:
        path = Path(self.dir.name) / name
        path.write_text(
            content if isinstance(content, str) else json.dumps(content),
            encoding="utf-8",
        )
        return str(path)

    def write_units(self, reports: list, prefix: str = "u") -> list[str]:
        return [self.write(f"{prefix}{i}.json", r) for i, r in enumerate(reports)]

    def run_gate(self, *paths: str) -> tuple[int, str, str]:
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            code = check_gcov.main(list(paths))
        return code, out.getvalue(), err.getvalue()

    def test_floors_pass_at_the_boundary_and_fail_below_it(self) -> None:
        # library: 40 + 40 + 9 + 9 + 10 of 50 + 50 + 10 + 10 + 10 = 108/130 = 83.1 %
        code, out, _ = self.run_gate(*self.write_units(units((40, 50), (40, 50), (60, 100))))
        self.assertEqual(code, 0, out)
        self.assertIn("ok  library  branches 108/130 = 83.1% (floor 80%)", out)
        self.assertIn("ok  cli      branches 60/100 = 60.0% (floor 60%)", out)
        self.assertIn("u0.json:adapt_model_bit.h", out)
        self.assertIn("u1.json:adapt_model_bit.h", out)
        self.assertIn("adapt_archive.c", out)
        # exactly the floor passes; one branch fewer fails
        code, out, _ = self.run_gate(
            *self.write_units(units((40, 50), (40, 50), (60, 100), header=(8, 10), archive=(8, 10)), "b")
        )
        self.assertEqual(code, 0, out)
        self.assertIn("104/130 = 80.0%", out)
        code, out, _ = self.run_gate(
            *self.write_units(units((39, 50), (40, 50), (60, 100), header=(8, 10), archive=(8, 10)), "c")
        )
        self.assertEqual(code, 1)
        self.assertIn("LOW library", out)
        code, out, _ = self.run_gate(*self.write_units(units((50, 50), (50, 50), (59, 100)), "d"))
        self.assertEqual(code, 1)
        self.assertIn("LOW cli", out)

    def test_a_missing_or_duplicated_source_fails(self) -> None:
        paths = self.write_units(units((50, 50), (50, 50), (90, 100)))
        code, _, err = self.run_gate(*paths[:3], *paths[4:])
        self.assertEqual(code, 1)
        self.assertIn("lacks ['cadapt.c']", err)
        code, _, err = self.run_gate(*paths[:5])
        self.assertEqual(code, 1)
        self.assertIn("lacks ['cadapt_fs.c']", err)
        code, _, err = self.run_gate(*paths[:4], paths[5])
        self.assertEqual(code, 1)
        self.assertIn("lacks ['cadapt_folder.c']", err)
        code, _, err = self.run_gate(*paths[:2], *paths[3:])
        self.assertEqual(code, 1)
        self.assertIn("lacks ['adapt_archive.c']", err)
        code, _, err = self.run_gate(*paths, paths[0])
        self.assertEqual(code, 1)
        self.assertIn("duplicate source evidence", err)
        twice = self.write("twice.json", report({"adapt_decode.c": (5, 5), "adapt_encode.c": (5, 5)}))
        code, _, err = self.run_gate(twice, *paths[1:])
        self.assertEqual(code, 1)
        self.assertIn("duplicate source evidence", err)

    def test_other_sources_are_ignored_and_paths_are_matched_by_name(self) -> None:
        reports = units((50, 50), (50, 50), (90, 100))
        reports[0]["files"][0]["file"] = "/build/../c/adapt_decode.c"
        reports[3]["files"].append(report({"tests/test_adapt_decode.c": (0, 100)})["files"][0])
        code, out, _ = self.run_gate(*self.write_units(reports))
        self.assertEqual(code, 0, out)
        self.assertNotIn("test_adapt_decode", out)

    def test_units_are_grouped_by_name_so_a_new_unit_counts_the_day_it_exists(self) -> None:
        """The groups come from the names, not a list: a unit added to the
        tree is counted toward its group without an edit here or in the
        Makefile, whose COVUNITS is the wildcard of the units."""
        self.assertEqual(check_gcov.group_of("adapt_new_stage.c"), "library")
        self.assertEqual(check_gcov.group_of("adapt_new_stage.h"), "library")
        self.assertEqual(check_gcov.group_of("cadapt_new_side.c"), "cli")
        self.assertEqual(check_gcov.group_of("cadapt.c"), "cli")
        for other in ("adapt.h", "stdio.h", "test_adapt_decode.c", "example.h", "fuzz_decode.c"):
            self.assertIsNone(check_gcov.group_of(other), other)
        # a new library unit's branches count toward the library's rate
        reports = units((50, 50), (50, 50), (90, 100))
        reports.append(report({"adapt_new_stage.c": (0, 100)}))
        code, out, _ = self.run_gate(*self.write_units(reports))
        self.assertEqual(code, 1, out)
        self.assertIn("LOW library", out)
        # and the expected sources are the tree's: every unit, every header with a function body
        expected = check_gcov.expected_sources()
        self.assertEqual({n for n in expected if n.endswith(".c")}, {p.name for p in HERE.parent.glob("*.c")})
        self.assertIn("adapt_model_bit.h", expected)
        self.assertNotIn("cadapt_fs.h", expected)  # declarations only
        self.assertNotIn("adapt.h", expected)
        with tempfile.TemporaryDirectory() as scratch:
            tree = Path(scratch)
            (tree / "adapt_x.c").write_text("int x;\n")
            (tree / "adapt_y.h").write_text("static int y(int a) {\n    return a;\n}\n")
            (tree / "adapt_z.h").write_text("int z(int a);\nstatic int q;\n")
            (tree / "cadapt_w.h").write_text("static inline int w(int a,\n                    int b) { return a + b; }\n")
            self.assertEqual(check_gcov.expected_sources(tree), {"adapt_x.c", "adapt_y.h", "cadapt_w.h"})

    def test_malformed_reports_fail_closed(self) -> None:
        paths = self.write_units(units((50, 50), (50, 50), (90, 100)))
        for name, content in [
            ("not-json.json", "{"),
            ("version.json", report({"adapt_decode.c": (5, 5)}, version="2")),
            ("no-files.json", {"format_version": "1", "files": []}),
            (
                "count.json",
                {
                    "format_version": "1",
                    "files": [
                        {
                            "file": "adapt_decode.c",
                            "lines": [{"branches": [{"count": "1"}]}],
                        }
                    ],
                },
            ),
            (
                "negative.json",
                {
                    "format_version": "1",
                    "files": [
                        {
                            "file": "adapt_decode.c",
                            "lines": [{"branches": [{"count": -1}]}],
                        }
                    ],
                },
            ),
        ]:
            code, _, err = self.run_gate(self.write(name, content), paths[1], paths[2], paths[3])
            self.assertEqual(code, 1, name)
            self.assertIn("invalid coverage report", err, name)
        code, _, err = self.run_gate(str(Path(self.dir.name) / "absent.json"), paths[1], paths[2], paths[3])
        self.assertEqual(code, 1)
        self.assertIn("invalid coverage report", err)

    def test_zero_branches_is_zero_percent(self) -> None:
        code, out, _ = self.run_gate(*self.write_units(units((0, 0), (0, 0), (90, 100), header=(0, 0), archive=(0, 0))))
        self.assertEqual(code, 1)
        self.assertIn("0/0 = 0.0%", out)


if __name__ == "__main__":
    sys.exit(unittest.main())
