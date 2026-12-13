"""Check the Windows provider's write paths without a Windows SDK."""

import json
import os
from pathlib import Path
import re
import sys
import unittest


WIN = Path(__file__).resolve().parents[1] / "win" / "src"
PROVIDER = Path(os.environ.get("PULP_UIA_PROVIDER_HEADER",
                               WIN / "accessibility_win_providers.hpp"))
if len(sys.argv) > 1 and sys.argv[1].endswith(".hpp"):
    # CTest names the header on the command line so the selector sees the input.
    PROVIDER = Path(sys.argv.pop(1))


def body(source, signature):
    signature_start = source.find(signature)
    if signature_start < 0:
        raise AssertionError(f"Missing declaration for {signature}")
    start = signature_start + len(signature)
    start = source.index("{", start) + 1
    depth = 1
    for end in range(start, len(source)):
        depth += int(source[end] == "{") - int(source[end] == "}")
        if depth == 0:
            return " ".join(source[start:end].split())
    raise AssertionError(f"Unclosed body for {signature}")


class UiaProviderContract(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = re.sub(r"//[^\n]*|/\*[\s\S]*?\*/", "", PROVIDER.read_text(encoding="utf-8"))

    def test_disabled_view_rejects_both_setters_before_writing(self):
        for argument, write in (("double val", "set_current_value("),
                                ("LPCWSTR val", "set_text(")):
            with self.subTest(argument=argument):
                setter = body(self.source, f"SetValue({argument}) override")
                self.assertRegex(setter,
                                 r"if \(!call\) return UIA_E_ELEMENTNOTAVAILABLE;.*"
                                 r"if \(!is_enabled\(view\)\) return UIA_E_ELEMENTNOTENABLED;.*"
                                 + re.escape(write))
                enabled = body(self.source, "static bool is_enabled(View* view)")
                self.assertIn(
                    'view->effectively_enabled() && view->access_disabled() != "true"', enabled
                )

    def test_slider_read_only_matches_each_pattern_setter(self):
        signature = "get_IsReadOnly(BOOL* pRetVal) override"
        self.assertEqual(self.source.count(signature), 2,
                         "Value and RangeValue need separate getters")
        value_provider = body(self.source, "class ValueProvider final : public IValueProvider")
        range_getter = body(self.source, signature)
        value_getter = body(value_provider, signature)
        for getter, setter_argument, capability, write in (
            (range_getter, "double val", "writable_range_iface", "vif->set_current_value(val)"),
            (value_getter, "LPCWSTR val", "editable_text_iface", "tif->set_text(utf8)"),
        ):
            with self.subTest(pattern=capability):
                self.assertIn(
                    f"*pRetVal = is_enabled(view) && {capability}(view) ? FALSE : TRUE;",
                    getter,
                )
                setter = body(self.source, f"SetValue({setter_argument}) override")
                self.assertRegex(setter, re.escape(f"{capability}(view)") +
                                 r".*" + re.escape(write))
                self.assertIn("return UIA_E_NOTSUPPORTED;", setter)
        self.assertIn(
            "uia::range_value_is_writable(role_or_none(view)) ? value_iface(view) : nullptr",
            body(self.source, "writable_range_iface(View* view)"),
        )
        self.assertIn("tif->is_editable()", body(self.source, "editable_text_iface(View* view)"))
        for entry in ("QueryInterface(REFIID riid, void** ppv) override",
                      "GetPatternProvider(PATTERNID patternId,"):
            with self.subTest(entry=entry):
                discovery = body(self.source, entry)
                self.assertIn("supports_range_value(call.view())", discovery)
                self.assertIn("supports_value(call.view())", discovery)
                self.assertIn("value_provider_", discovery)
        self.assertIn("value_iface(view) != nullptr",
                      body(self.source, "static bool supports_value(View* view)"))


class ScriptInputManifest(unittest.TestCase):
    def test_manifest_declares_every_source_the_contract_reads(self):
        root = Path(__file__).resolve().parents[3]
        manifest = root / "test" / "ctest_script_inputs" / "tests" / "uia-provider-contract.json"
        if not manifest.is_file():
            self.skipTest("script-input manifest is not part of this layout")
        inputs = json.loads(manifest.read_text(encoding="utf-8"))["record"]["inputs"]
        default_provider = WIN / "accessibility_win_providers.hpp"
        self.assertIn(default_provider.relative_to(root).as_posix(), inputs,
                      "a provider header edit must reselect this contract test")


if __name__ == "__main__":
    unittest.main()
