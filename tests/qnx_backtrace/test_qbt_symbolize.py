"""Tests for qnx_backtrace/qbt_symbolize.py: symbolizing frames, C++ name
demangling and qmd leak aggregation.

Uses unittest, so it runs with or without pytest:

    make test-unit                              # from the repository root
    python3 tests/qnx_backtrace/test_qbt_symbolize.py
"""

import importlib.util
import io
import os
import shutil
import tempfile
import unittest
from pathlib import Path
from unittest import mock

_SPEC = importlib.util.spec_from_file_location(
    "qbt_symbolize",
    Path(__file__).resolve().parents[2] / "qnx_backtrace" / "qbt_symbolize.py",
)
qbt = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(qbt)

HAVE_CPPFILT = shutil.which("c++filt") is not None

CXX_DUMP = """\
=== qmd 1.0 leak report: pid 1 time 0 trigger exit
# stats allocs=2 frees=0 live=2 bytes=128
# map 0 /tmp/app vaddr=0x1000 reloc=0x1000 buildid=-
# map 3 /system/lib/libc++.so.2 vaddr=0x2000 reloc=0x2000 buildid=-
--- leak #1 size=64 tid=1 seq=1
  #0  0x0000000000002080 libc++.so.2+0x80 (map 3)
  #1  0x0000000000001080 app+0x80 (map 0)
  #2  0x0000000000001090 app+0x90 (map 0)
"""


class FakeElf:
    """Stand-in for ElfInfo: addr -> (name, offset) from a fixed table."""

    def __init__(self, symbols: dict[int, tuple[str, int]]) -> None:
        self.symbols = symbols
        self.path = "<fake>"

    def lookup(self, addr: int) -> tuple[str, int] | None:
        return self.symbols.get(addr)


class TwoModuleResolver:
    """Stand-in for ModuleResolver: two modules with fixed symbol tables."""

    def __init__(self) -> None:
        self.elves = {
            "app": FakeElf({0x80: ("_Z11leak_stringv", 0x28), 0x90: ("main", 0x14)}),
            "libc++.so.2": FakeElf({0x80: ("_Znwm", 0x1C)}),
        }

    def resolve(self, modname: str, buildid: str | None):
        return self.elves.get(modname.rsplit("/", 1)[-1]), "ok"


def feed(aggregator: qbt.LeakAggregator, frames: list[tuple[str, str]]) -> None:
    """Feed one 64-byte leak record; frames are (module, 'func+0xoff')."""
    aggregator.start(64)
    for mod, func in frames:
        aggregator.frame(mod, func)
    aggregator.end()


def run_pipeline(dump: str, demangler=None) -> str:
    out = io.StringIO()
    qbt.symbolize(
        io.StringIO(dump).readlines(), TwoModuleResolver(), out=out, demangler=demangler
    )
    return out.getvalue()


class LeakAggregatorTest(unittest.TestCase):
    def test_site_is_first_frame_outside_qmd(self):
        agg = qbt.LeakAggregator()
        feed(
            agg,
            [
                ("libqmd.so", "track_alloc+0x54"),
                ("libqmd.so", "malloc+0xc8"),
                ("app", "leak_small+0x10"),
                ("app", "main+0x14"),
            ],
        )
        self.assertEqual(list(agg.sites), ["app!leak_small+0x10"])

    def test_site_skips_mangled_operator_new_frames(self):
        agg = qbt.LeakAggregator()
        feed(
            agg,
            [
                ("libqmd.so", "malloc+0xc8"),
                ("libc++.so.2", "_Znwm+0x1c"),
                ("app", "_Z11leak_stringv+0x28"),
                ("app", "main+0x20"),
            ],
        )
        self.assertEqual(list(agg.sites), ["app!_Z11leak_stringv+0x28"])

    def test_site_skips_demangled_operator_new_frames(self):
        agg = qbt.LeakAggregator()
        feed(
            agg,
            [
                ("libqmd.so", "malloc+0xc8"),
                ("libc++.so.2", "operator new(unsigned long)+0x1c"),
                ("libc++.so.2", "operator new[](unsigned long)+0x10"),
                ("app", "leak_array()+0x30"),
            ],
        )
        self.assertEqual(list(agg.sites), ["app!leak_array()+0x30"])

    def test_leak_with_only_allocator_frames_has_no_site(self):
        agg = qbt.LeakAggregator()
        feed(agg, [("libqmd.so", "malloc+0xc8"), ("libc++.so.2", "_Znwm+0x1c")])
        self.assertEqual(agg.no_site, 1)

    def test_site_skips_unresolved_frames(self):
        agg = qbt.LeakAggregator()
        feed(
            agg,
            [
                ("libqmd.so", "malloc+0xc8"),
                ("libfoo.so", None),
                ("app", "leak_small+0x10"),
            ],
        )
        self.assertEqual(list(agg.sites), ["app!leak_small+0x10"])

    def test_counts_and_bytes_are_kept_per_site(self):
        agg = qbt.LeakAggregator()
        for _ in range(3):
            feed(agg, [("libqmd.so", "malloc+0xc8"), ("app", "leak_a+0x10")])
        agg.start(4096)
        agg.frame("libqmd.so", "malloc+0xc8")
        agg.frame("app", "leak_b+0x4")
        agg.end()
        self.assertEqual(agg.total_leaks, 4)
        self.assertEqual(agg.total_bytes, 3 * 64 + 4096)
        self.assertEqual(agg.sites["app!leak_a+0x10"]["count"], 3)
        self.assertEqual(agg.sites["app!leak_b+0x4"]["bytes"], 4096)

    def test_sample_stack_keeps_skipped_frames(self):
        agg = qbt.LeakAggregator()
        feed(
            agg,
            [
                ("libqmd.so", "malloc+0xc8"),
                ("libc++.so.2", "_Znwm+0x1c"),
                ("app", "leak_string+0x28"),
            ],
        )
        out = io.StringIO()
        agg.report(out, stacks=True)
        self.assertIn("_Znwm+0x1c  (libc++.so.2)", out.getvalue())


class DemanglerTest(unittest.TestCase):
    def test_plain_c_names_pass_through(self):
        dm = qbt.Demangler()
        self.assertEqual(dm("leak_small"), "leak_small")
        self.assertEqual(dm("_start"), "_start")

    def test_can_be_disabled(self):
        dm = qbt.Demangler(enabled=False)
        self.assertEqual(dm("_Z11leak_stringv"), "_Z11leak_stringv")

    def test_falls_back_to_mangled_name_when_tool_is_missing(self):
        dm = qbt.Demangler(tool="qbt_symbolize_no_such_binary")
        self.assertEqual(dm("_Z11leak_stringv"), "_Z11leak_stringv")

    @unittest.skipUnless(HAVE_CPPFILT, "c++filt not installed")
    def test_resolves_cxx_names_with_cppfilt(self):
        dm = qbt.Demangler()
        self.assertEqual(dm("_Z11leak_stringv"), "leak_string()")
        self.assertEqual(dm("_Znwm"), "operator new(unsigned long)")
        self.assertEqual(
            dm("_ZNSt3__16vectorIiNS_9allocatorIiEEE9push_backERKi"),
            "std::__1::vector<int, std::__1::allocator<int> >::push_back(int const&)",
        )

    def test_demangle_frame_keeps_offset(self):
        dm = qbt.Demangler(enabled=False)
        self.assertEqual(
            qbt.demangle_frame("_Z11leak_stringv+0x28", dm), "_Z11leak_stringv+0x28"
        )
        self.assertIsNone(qbt.demangle_frame(None, dm))


CXX_DUMP_F = CXX_DUMP.replace(
    "app+0x80 (map 0)", "app+0x80 (map 0) [_Z11leak_stringv+0x28]"
)


class SymbolizePipelineTest(unittest.TestCase):
    def test_target_named_frames_are_demangled_in_place(self):
        out = run_pipeline(CXX_DUMP_F)
        self.assertIn(
            "[_Z11leak_stringv+0x28]".replace("_Z11leak_stringv", "leak_string()"), out
        )
        self.assertIn("  #2  0x0000000000001090 app+0x90 (map 0) -> main+0x14", out)

    def test_target_named_frames_keep_mangled_names_when_disabled(self):
        out = run_pipeline(CXX_DUMP_F, demangler=qbt.Demangler(enabled=False))
        self.assertIn(" (map 0) [_Z11leak_stringv+0x28]\n", out)

    def test_resolved_frames_are_appended_to_each_frame_line(self):
        out = run_pipeline(CXX_DUMP, demangler=qbt.Demangler(enabled=False))
        self.assertIn("-> _Z11leak_stringv+0x28", out)

    @unittest.skipUnless(HAVE_CPPFILT, "c++filt not installed")
    def test_resolved_frames_are_demangled(self):
        out = run_pipeline(CXX_DUMP)
        self.assertIn("-> leak_string()+0x28", out)
        self.assertIn("-> operator new(unsigned long)+0x1c", out)

    @unittest.skipUnless(HAVE_CPPFILT, "c++filt not installed")
    def test_leak_view_names_the_cxx_allocation_function(self):
        agg = qbt.LeakAggregator()
        out = io.StringIO()
        qbt.symbolize(
            io.StringIO(CXX_DUMP).readlines(),
            TwoModuleResolver(),
            out=out,
            aggregator=agg,
            quiet=True,
        )
        agg.report(out)
        self.assertIn("app!leak_string()+0x28", out.getvalue())


class ModuleResolverTest(unittest.TestCase):
    """Locating ELF files by module name (the files here are empty: only
    whether and where a module is found is checked)."""

    def setUp(self):
        root = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, root, ignore_errors=True)
        self.root = root
        self.make("sdk/target/qnx/aarch64le/lib/libc.so.6")
        self.make("sdk/target/qnx/x86_64/lib/libc.so.6")
        self.make("app/bin/myapp")
        self.make("app/lib/libmine.so")
        self.resolver = qbt.ModuleResolver("", "aarch64le", [str(root / "app")])

    def resolver_path(self, arch):
        return str(self.root / "sdk" / "target" / "qnx" / arch / "lib" / "libc.so.6")

    def make(self, relative):
        path = self.root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.touch()
        return path

    def test_lib_values_are_split_on_colons_and_expand_the_home_directory(self):
        with mock.patch.dict(os.environ, {"HOME": "/home/tester"}):
            dirs = qbt.split_dirs(["~/sdk:~/out", "/opt::~/sdk"])
        self.assertEqual(dirs, ["/home/tester/sdk", "/home/tester/out", "/opt"])

    def test_module_in_the_search_directory_itself_is_found(self):
        self.make("app/myapp")
        self.assertEqual(
            self.resolver.find(str(self.root / "app"), "myapp"),
            [str(self.root / "app" / "myapp")],
        )

    def test_module_in_a_subdirectory_of_the_search_directory_is_found(self):
        self.assertEqual(
            self.resolver.find(str(self.root / "app"), "myapp"),
            [str(self.root / "app" / "bin" / "myapp")],
        )

    def test_module_in_the_directory_itself_is_preferred_over_subdirectories(self):
        self.make("app/myapp")
        self.assertEqual(
            self.resolver.find(str(self.root / "app"), "myapp"),
            [str(self.root / "app" / "myapp")],
        )

    def test_symbol_sidecar_beside_a_nested_file_is_a_candidate(self):
        sidecar = self.make("app/bin/myapp.sym")
        sidecar.write_bytes(b"x" * 64)
        self.assertEqual(
            self.resolver.find(str(self.root / "app"), "myapp"),
            [str(self.root / "app" / "bin" / "myapp"), str(sidecar)],
        )

    def test_files_of_the_target_architecture_come_before_other_architectures(self):
        self.resolver = qbt.ModuleResolver("", "x86_64", [str(self.root / "sdk")])
        found = self.resolver.find(str(self.root / "sdk"), "libc.so.6")
        self.assertEqual(
            found[0],
            str(self.root / "sdk" / "target" / "qnx" / "x86_64" / "lib" / "libc.so.6"),
        )
        self.assertEqual(len(found), 2)

    def test_module_that_exists_nowhere_is_not_found(self):
        resolver = qbt.ModuleResolver("", "aarch64le", [str(self.root / "empty")])
        self.assertEqual(resolver.find(str(self.root / "empty"), "myapp"), [])
        self.assertEqual(resolver.resolve("/data/var/tmp/myapp", None)[1], "no-elf")

    def test_search_directories_are_looked_up_before_the_sdk(self):
        self.make("app/libmine.so")
        resolver = qbt.ModuleResolver(
            str(self.root / "sdk"), "aarch64le", [str(self.root / "app")]
        )
        resolver._info = (
            lambda path: path
        )  # return the path itself instead of parsing it
        elf, status = resolver.resolve("/lib/libc.so.6", None)
        self.assertEqual(
            (elf, status), (self.resolver_path("aarch64le"), "no-buildid-check")
        )


if __name__ == "__main__":
    unittest.main()
