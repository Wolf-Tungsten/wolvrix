#!/usr/bin/env python3

import unittest

from wolvrix import _compile_reg_to_mem_kwargs, _compile_run_pass


class RegToMemOptionTest(unittest.TestCase):
    def test_default_does_not_change_pass_arguments(self) -> None:
        self.assertEqual(_compile_reg_to_mem_kwargs({}), [])
        self.assertEqual(_compile_reg_to_mem_kwargs({"profitability_filter": None}), [])
        self.assertEqual(_compile_run_pass("reg_to_mem", [], {}), ("reg-to-mem", []))

    def test_profitability_filter_is_forwarded(self) -> None:
        for value in ("none", "verilator-v1"):
            with self.subTest(value=value):
                expected = ["-profitability-filter", value]
                self.assertEqual(
                    _compile_reg_to_mem_kwargs({"profitability_filter": value}),
                    expected,
                )
                self.assertEqual(
                    _compile_run_pass("reg-to-mem", [], {"profitability_filter": value}),
                    ("reg-to-mem", expected),
                )

    def test_profitability_filter_coexists_with_existing_options(self) -> None:
        self.assertEqual(
            _compile_reg_to_mem_kwargs(
                {
                    "ordered_writes": True,
                    "min_element_count": 32,
                    "profitability_filter": "verilator-v1",
                }
            ),
            [
                "-ordered-writes",
                "-min-element-count",
                "32",
                "-profitability-filter",
                "verilator-v1",
            ],
        )

    def test_profitability_filter_is_strictly_validated(self) -> None:
        for value in (
            "", "verilator", "verilator_v1", "Verilator-v1", " none", "none ",
            False, 1, [], {},
        ):
            with self.subTest(value=value):
                with self.assertRaisesRegex(ValueError, "profitability_filter"):
                    _compile_reg_to_mem_kwargs({"profitability_filter": value})

    def test_decoded_write_options(self) -> None:
        self.assertEqual(_compile_reg_to_mem_kwargs({"share_write_guards": True}), ["-share-write-guards"])
        self.assertEqual(_compile_reg_to_mem_kwargs({"share_write_guards": False}), [])
        with self.assertRaisesRegex(ValueError, "share_write_guards"):
            _compile_reg_to_mem_kwargs({"share_write_guards": "false"})
        self.assertEqual(_compile_reg_to_mem_kwargs({"normalize_write_conflicts": True}), ["-normalize-write-conflicts"])
        self.assertEqual(_compile_reg_to_mem_kwargs({"normalize_write_conflicts": False}), [])
        with self.assertRaisesRegex(ValueError, "normalize_write_conflicts"):
            _compile_reg_to_mem_kwargs({"normalize_write_conflicts": "false"})
        self.assertEqual(_compile_reg_to_mem_kwargs({"prove_mux_write_guards": True}), ["-prove-mux-write-guards"])
        self.assertEqual(_compile_reg_to_mem_kwargs({"prove_mux_write_guards": False}), [])
        with self.assertRaisesRegex(ValueError, "prove_mux_write_guards"):
            _compile_reg_to_mem_kwargs({"prove_mux_write_guards": "false"})
        self.assertEqual(_compile_run_pass("reg-to-mem", [], {
            "group_report": "my groups.jsonl", "min_decoded_write_alternatives": 1,
        }), ("reg-to-mem", ["-min-decoded-write-alternatives", "1", "-group-report", "my groups.jsonl"]))
        for value in (0, -1, True, "8", 1.5):
            with self.subTest(value=value), self.assertRaisesRegex(ValueError, "min_decoded_write"):
                _compile_reg_to_mem_kwargs({"min_decoded_write_alternatives": value})
        with self.assertRaisesRegex(ValueError, "group_report"):
            _compile_reg_to_mem_kwargs({"group_report": ""})

    def test_unknown_named_options_remain_rejected(self) -> None:
        with self.assertRaisesRegex(TypeError, "unknown_filter"):
            _compile_reg_to_mem_kwargs({"unknown_filter": "verilator-v1"})


if __name__ == "__main__":
    unittest.main()
