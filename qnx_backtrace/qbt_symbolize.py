#!/usr/bin/env python3
"""qbt_symbolize.py — resolve qbt output addresses to function names.

qbt (QNX process thread backtrace tool) prints raw PC addresses per frame,
module-relative offsets and a memory map with build IDs:

    # map 4 /proc/boot/libc.so.6 vaddr=0x50c186a000 reloc=0x50c186a000 buildid=f796...
    --- tid 1 "" REPLY prio 10
      #0  0x00000050c18b9dd8 libc.so.6+0x4fdd8 (map 4)

The frame offset equals the link-time ELF vaddr of the PC (pc - reloc), so
each frame can be looked up in the symtab of the matching ELF file.  Modules
are located by basename in, in order:

    1. --lib DIR:DIR    directories holding ELF files (repeatable; "~" is expanded).
       Each is searched for the module's file name, first in the directory itself,
       then in all of its subdirectories; among equally named files, those in a
       directory named after --arch come first
    2. QNX SDK target dirs for --arch: <sdk>/target/qnx/<arch>/{lib,usr/lib,
       bin,sbin,usr/bin,usr/sbin,lib/dll,usr/libexec}, where <sdk> is --sdk
       (default: $QNX_HOME; skipped when neither is given)
    3. the current directory

When qbt printed a build ID, a candidate whose build ID matches is preferred
and mismatches are reported.  ELF files are parsed natively (symtab, or the
QNX ".sym" sibling file for stripped binaries; dynsym as last resort).

Mixed symbol availability
-------------------------
qbt -f resolves function names ON THE TARGET via libunwind-nto and appends
them in brackets:

      #0  0x00000050c18b9dd8 libc.so.6+0x4fdd8 (map 4) [SignalWaitinfoMask+0x8]

Modules whose ELF on the target has no symbol table (e.g. stripped IFS
binaries) come back as "[?+0x0]".  This script then:

  * skips frames the target already named (the target read the real, running
    binary, so its answer is authoritative),
  * resolves only the remaining frames ("[?+0x0]" or no bracket at all) from
    the host-side ELF, using the QNX ".sym" sidecars the SDK ships for
    stripped binaries.

Use --re-resolve to also re-resolve frames the target already named (e.g. to
upgrade a dynsym name to a full symtab name, or to add a local/static symbol).

Usage:
    python3 qbt_symbolize.py [options] [file|-]     # default: stdin
Options:
    --sdk DIR     QNX SDP root (default $QNX_HOME)
    --arch ARCH   target arch, e.g. aarch64le (default aarch64le)
    --lib DIR:DIR  directories holding ELF files (repeatable; searched recursively),
                   e.g. --lib ~/qnx800:~/workspace/qnx/qnx_debug_tool/build
    --re-resolve  also re-resolve frames qbt -f already named on the target
    --leaks       aggregate qmd leak records by allocation site (qmd dumps)
    --top N       with --leaks: top N sites by bytes (default 20)
    --stacks      with --leaks: also print a sample backtrace per site
    --qmd-lib NAME  qmd lib basename skipped as caller (default libqmd.so)
    --no-demangle   keep C++ names mangled (default: demangle with c++filt)

C++ names
---------
Symbol tables hold mangled names (_Z11leak_stringv, _Znwm, ...).  By default
they are demangled with the host's c++filt (one call per unique name,
cached); without c++filt, or with --no-demangle, the mangled name is shown.

In --leaks mode the allocation site is the first frame outside the qmd
library AND outside operator new / operator new[], so C++ allocations
(std::string, std::vector, make_shared, ...) are attributed to the function
that allocated the object, not to operator new.
"""

import argparse
import bisect
import os
import re
import shutil
import struct
import subprocess
import sys
from collections.abc import Iterable
from typing import IO

# qbt frame (no -f): "  #12  0x0000005661ed6efc libc.so.6+0x4fdd8 (map 4)",
# or "  #12  0x0000005661ed6efc ???"
# qbt frame (-f):     same, plus trailing " [func+0xoff]" (or " [?+0x0]" when the
#                     module on the target has no symbol table)
FRAME_RX = re.compile(
    r"^\s*#(\d+)\s+(0x[0-9a-fA-F]+)\s+(\S+)\+0x([0-9a-fA-F]+)"
    r"(?:\s+\(map (\d+)\))?"
    r"(?:\s+\[([^\]]*)\])?$"
)
# qbt frame with unknown module: "  #12  0x0000005661ed6efc ???"
FRAME_RX_UNKNOWN = re.compile(
    r"^\s*#(\d+)\s+(0x[0-9a-fA-F]+)\s+\?\?\s*(?:\[([^\]]*)\])?$"
)
MAP_RX = re.compile(
    r"^# map (\d+) (\S+) vaddr=0x([0-9a-fA-F]+) reloc=0x([0-9a-fA-F]+) buildid=(\S+)$"
)
# qmd leak header: "--- leak #12 size=4096 tid=1 seq=606"
LEAK_RX = re.compile(r"^--- leak #(\d+) size=(\d+) tid=(\d+) seq=(\d+)$")


# Itanium C++ ABI mangled names of operator new / operator new[] (all
# overloads: plain, nothrow, aligned).  These are allocation wrappers: the
# caller of operator new is the allocation site.
OPERATOR_NEW_PREFIXES = ("_Znwm", "_Znam")


def is_operator_new(func: str | None) -> bool:
    """True for 'operator new...' frames, mangled or demangled, with or
    without a '+0xoff' suffix."""
    if not func:
        return False
    name = func.rsplit("+0x", 1)[0]
    return name.startswith(OPERATOR_NEW_PREFIXES) or name.startswith("operator new")


# -------------------------------------------------------------- C++ demangling


class Demangler:
    """Demangle C++ names with c++filt, caching per unique name.

    Falls back to the mangled name when disabled, when c++filt is not
    installed, or when the tool fails on a given name.
    """

    _TIMEOUT_S = 10

    def __init__(self, enabled: bool = True, tool: str = "c++filt") -> None:
        self.enabled = enabled and shutil.which(tool) is not None
        self.tool = tool
        self.cache: dict[str, str] = {}

    def __call__(self, name: str) -> str:
        if not self.enabled or not name.startswith("_Z"):
            return name
        if name not in self.cache:
            self.cache[name] = self._demangle(name)
        return self.cache[name]

    def _demangle(self, name: str) -> str:
        try:
            result = subprocess.run(
                [self.tool, name],
                capture_output=True,
                text=True,
                timeout=self._TIMEOUT_S,
            )
        except (OSError, subprocess.TimeoutExpired):
            return name
        demangled = result.stdout.strip()
        return demangled if result.returncode == 0 and demangled else name


def demangle_frame(func: str | None, demangler: Demangler | None) -> str | None:
    """Demangle the function part of 'name+0xoff', keeping the offset."""
    if not func or demangler is None:
        return func
    name, sep, off = func.rpartition("+0x")
    return f"{demangler(name)}{sep}{off}" if sep else demangler(func)


# ---------------------------------------------------------------- ELF parsing


class ElfInfo:
    """Parsed ELF64: build ID + (value, size, name) symbol list."""

    def __init__(self, path: str) -> None:
        self.path = path
        self.buildid = None
        self.symbols = []  # [(st_value, st_size, name)] sorted by value
        self._parse(open(path, "rb").read())

    def _parse(self, data):
        if len(data) < 64 or data[:4] != b"\x7fELF" or data[4] != 2:
            raise ValueError("not a 64-bit ELF")
        self.data = data
        end = "<" if data[5] == 1 else ">"
        self.end = end
        # ELF64: e_phoff@0x20, e_shoff@0x28; sizes/counts from 0x36
        self._e_phoff = struct.unpack_from(end + "Q", data, 0x20)[0]
        self._e_shoff = struct.unpack_from(end + "Q", data, 0x28)[0]
        self._e_phentsize, self._e_phnum, self._e_shentsize, self._e_shnum = (
            struct.unpack_from(end + "HHHH", data, 0x36)
        )
        self._notes()
        sh = self._sections()
        if not self._symtab(sh, 2):  # SHT_SYMTAB
            self._symtab(sh, 11)  # SHT_DYNSYM fallback

    def _sections(self):
        out = []
        for i in range(self._e_shnum):
            off = self._e_shoff + i * self._e_shentsize
            name, typ, flags, addr, offset, size, link, info, align, entsize = (
                struct.unpack_from(self.end + "IIQQQQIIQQ", self.data, off)
            )
            out.append(
                {
                    "name": name,
                    "type": typ,
                    "offset": offset,
                    "size": size,
                    "link": link,
                    "entsize": entsize,
                }
            )
        shstr = self._section_data(out[self._e_shnum - 1]) if self._e_shnum else b""
        for s in out:
            n = s["name"]
            s["sname"] = shstr[n : shstr.find(b"\0", n)].decode("latin1") if n else ""
        return out

    def _section_data(self, s):
        return self.data[s["offset"] : s["offset"] + s["size"]]

    def _notes(self):
        for i in range(self._e_phnum):
            off = self._e_phoff + i * self._e_phentsize
            # ELF64 phdr: type, flags, offset, vaddr, paddr, filesz, memsz, align
            p_type, _flags, p_offset, _vaddr, _paddr, p_filesz = struct.unpack_from(
                self.end + "IIQQQQ", self.data, off
            )[0:6]
            if p_type != 4:  # PT_NOTE
                continue
            o, endoff = p_offset, p_offset + p_filesz
            while o + 12 <= endoff:
                n_namesz, n_descsz, n_type = struct.unpack_from(
                    self.end + "III", self.data, o
                )
                name = self.data[o + 12 : o + 12 + n_namesz]
                desc = o + 12 + ((n_namesz + 3) & ~3)
                if n_type == 3 and name.rstrip(b"\0") == b"GNU":  # NT_GNU_BUILD_ID
                    self.buildid = self.data[desc : desc + n_descsz].hex()
                o = desc + ((n_descsz + 3) & ~3)

    def _symtab(self, sections, want_type):
        for s in sections:
            if s["type"] != want_type or s["entsize"] != 24:
                continue
            strtab = (
                self._section_data(sections[s["link"]])
                if s["link"] < len(sections)
                else b""
            )
            syms = []
            for o in range(0, s["size"] - 23, 24):
                st_name, st_info = struct.unpack_from(
                    self.end + "IB", self.data, s["offset"] + o
                )
                st_value, st_size = struct.unpack_from(
                    self.end + "QQ", self.data, s["offset"] + o + 8
                )
                if st_value == 0 or st_size == 0 and st_info & 0xF != 2:
                    continue
                n = strtab[st_name : strtab.find(b"\0", st_name)]
                name = n.decode("latin1")
                if name:
                    syms.append((st_value, st_size, name))
            if syms:
                self.symbols = sorted(syms)
                return True
        return False

    def lookup(self, addr: int) -> tuple[str, int] | None:
        """Return (name, offset_in_func) or None."""
        vals = [s[0] for s in self.symbols]
        i = bisect.bisect_right(vals, addr) - 1
        while i >= 0:
            v, size, name = self.symbols[i]
            if (
                size and addr >= v + size
            ):  # inside another overlapping region? keep searching
                i -= 1
                continue
            return name, addr - v
        return None


# ------------------------------------------------------------- module resolver


def split_dirs(values: list[str]) -> list[str]:
    """Directories from --lib values: each value may hold several directories
    separated by ':'; '~' is expanded and repeats are dropped."""
    dirs = []
    for value in values:
        for part in value.split(":"):
            path = os.path.expanduser(part)
            if path and path not in dirs:
                dirs.append(path)
    return dirs


class ModuleResolver:
    def __init__(self, sdk: str, arch: str, dirs: list[str]) -> None:
        self.arch = arch
        # From --lib: searched recursively, before the directories below
        self.dirs = split_dirs(dirs)
        self.search = []
        if sdk and arch:
            self.search += [
                os.path.join(sdk, f"target/qnx/{arch}", sub)
                for sub in (
                    "lib",
                    "usr/lib",
                    "bin",
                    "sbin",
                    "usr/bin",
                    "usr/sbin",
                    "lib/dll",
                    "usr/libexec",
                )
            ]
        self.search.append(os.getcwd())
        self.cache = {}  # basename -> candidate file list | None
        self._infos: dict[str, ElfInfo | None] = {}  # path -> parsed ElfInfo
        # --lib directory -> file name -> paths, built by walking the directory once
        self._indexes: dict[str, dict[str, list[str]]] = {}

    def _info(self, path: str) -> ElfInfo | None:
        if path not in self._infos:
            try:
                self._infos[path] = ElfInfo(path)
            except (OSError, ValueError, struct.error):
                self._infos[path] = None
        return self._infos[path]

    def resolve(self, modname: str, buildid: str | None) -> tuple[ElfInfo | None, str]:
        """Return (ElfInfo|None, status_string)."""
        base = os.path.basename(modname)
        if base in self.cache:
            candidates = self.cache[base] or []
        else:
            found = []
            for d in self.dirs:
                found.extend(self.find(d, base))
            for d in self.search:
                if os.path.isfile(os.path.join(d, base)):
                    found.extend(self._with_sidecar(os.path.join(d, base)))
            self.cache[base] = found or None
            candidates = found

        if not candidates:
            return None, "no-elf"

        infos = [self._info(p) for p in candidates]
        # prefer build ID match, then first parseable
        for info in infos:
            if info and buildid and info.buildid == buildid:
                return info, "buildid-ok"
        for info in infos:
            if info and (not buildid or not info.buildid):
                return info, "no-buildid-check"
        for info in infos:
            if info:
                tag = "buildid-MISMATCH" if buildid and info.buildid else "ok"
                return info, tag
        return None, "parse-failed"

    @staticmethod
    def _with_sidecar(path: str) -> list[str]:
        """`path` and, when it is the larger file, the QNX symbol file next to it"""
        sym = path + ".sym"
        if os.path.isfile(sym) and os.path.getsize(sym) > os.path.getsize(path):
            return [path, sym]
        return [path]

    def find(self, directory: str, base: str) -> list[str]:
        """Files named `base` that can hold the symbols of a module: in
        `directory` itself or, when there is none, in the tree below it."""
        path = os.path.join(directory, base)
        if os.path.isfile(path):
            return self._with_sidecar(path)
        found = []
        for path in self._indexed(directory).get(base, []):
            found.extend(self._with_sidecar(path))
        # Keep the walk order, but put files from the target's architecture first:
        # an SDK holds the same library name under several architectures
        arch_dir = os.sep + self.arch + os.sep
        return sorted(found, key=lambda p: arch_dir not in p)

    def _indexed(self, directory: str) -> dict[str, list[str]]:
        if directory not in self._indexes:
            index: dict[str, list[str]] = {}
            for root, subdirs, files in os.walk(directory):
                subdirs.sort()  # a stable order from one run to the next
                for name in files:
                    index.setdefault(name, []).append(os.path.join(root, name))
            self._indexes[directory] = index
        return self._indexes[directory]

    def elf_for(self, modname):
        base = os.path.basename(modname)
        candidates = self.cache.get(base)
        return candidates[0] if candidates else None


# ------------------------------------------------------------------- pipeline


class LeakAggregator:
    """Aggregate qmd leak records by allocation site (--leaks).

    Key = first resolved frame outside the qmd library and outside
    operator new, module!func+0xoff.  Frames inside libqmd.so itself
    (track_alloc, the malloc wrapper, ...) and C++ operator new frames are
    skipped when picking the key but kept in the sample backtrace.
    """

    def __init__(self, qmd_lib: str = "libqmd.so") -> None:
        self.qmd_lib = qmd_lib
        self.cur: dict | None = None
        self.sites: dict[str, dict] = {}
        self.total_leaks = 0
        self.total_bytes = 0
        self.no_site = 0  # leaks with no usable caller frame

    def start(self, size: int) -> None:
        self.end()
        self.cur = {"size": size, "frames": []}

    def frame(self, mod: str | None, func: str | None) -> None:
        """Feed one frame; mod is the module basename, func is 'name+0xoff'
        (None when unresolved)."""
        if self.cur is not None:
            self.cur["frames"].append((mod, func))

    def end(self) -> None:
        if self.cur is None:
            return
        leak, self.cur = self.cur, None
        self.total_leaks += 1
        self.total_bytes += leak["size"]
        site = next(
            (
                f"{m}!{f}"
                for m, f in leak["frames"]
                if m is not None and m != self.qmd_lib and f and not is_operator_new(f)
            ),
            None,
        )
        if site is None:
            self.no_site += 1
            site = "(无可用调用方帧)"
        s = self.sites.setdefault(site, {"count": 0, "bytes": 0, "sample": leak})
        s["count"] += 1
        s["bytes"] += leak["size"]

    def report(
        self, out: IO[str] = sys.stdout, top: int = 20, stacks: bool = False
    ) -> None:
        self.end()
        ranked = sorted(
            self.sites.items(), key=lambda kv: kv[1]["bytes"], reverse=True
        )[:top]
        out.write(
            f"==== qmd 泄漏聚合: {self.total_leaks} 条泄漏, "
            f"{len(self.sites)} 个分配点, "
            f"{self.total_bytes} 字节 ====\n"
        )
        out.write(
            f'{"#":>3} {"次数":>6} {"字节":>10}  '
            f"分配点 (首个非 qmd / operator new 帧)\n"
        )
        for i, (site, s) in enumerate(ranked, 1):
            out.write(f'{i:>3} {s["count"]:>6} {s["bytes"]:>10}  {site}\n')
        if self.no_site:
            out.write(f"    ({self.no_site} 条泄漏无可用调用方帧)\n")
        if stacks:
            out.write("\n---- 样例回溯 (每分配点取第一条) ----\n")
            for site, s in ranked:
                out.write(f'\n[{site}] x{s["count"]} 共 {s["bytes"]} 字节\n')
                for m, f in s["sample"]["frames"]:
                    name = f if f else "?"
                    out.write(f'    {name}  ({m or "?"})\n')


def symbolize(
    lines: Iterable[str],
    resolver: ModuleResolver,
    out: IO[str] = sys.stdout,
    re_resolve: bool = False,
    aggregator: LeakAggregator | None = None,
    quiet: bool = False,
    demangler: Demangler | None = None,
) -> None:
    """Symbolize qbt output; warnings and the final summary go to stderr.

    Function names are demangled by demangler (a default Demangler when
    omitted; pass Demangler(enabled=False) to keep mangled names).  For a
    frame the target already named, the name inside the brackets is rewritten.

    Frames that qbt -f already named on the target are passed through
    unchanged (the target read the running binary, so its symbol is
    authoritative).  Only the remaining frames -- "[?+0x0]" or no bracket at
    all -- are resolved here from the host-side ELF.

    With an aggregator, qmd leak records ('--- leak ...' blocks) are collected
    in addition to (or, with quiet=True, instead of) the normal output.
    """
    if demangler is None:
        demangler = Demangler()

    def emit(s: str) -> None:
        if not quiet:
            out.write(s)

    maps = {}  # map index -> (modname, buildid)
    elfs = {}  # map index -> ElfInfo | None
    mismatched = {}  # map index -> bool (buildid mismatch, forced resolution)
    missing = {}  # modname -> status (elf not found)
    mismatch_names: dict[str, str] = {}  # modname -> elf path
    frames = {"noelf": 0, "nosym": 0, "mismatch": 0, "target": 0, "host": 0}

    for line in lines:
        if aggregator is not None:
            m = LEAK_RX.match(line)
            if m:
                aggregator.start(int(m.group(2)))
                emit(line)
                continue
            if aggregator.cur is not None and not (
                FRAME_RX.match(line) or FRAME_RX_UNKNOWN.match(line)
            ):
                aggregator.end()  # leak block ends at first non-frame line

        m = MAP_RX.match(line)
        if m:
            idx, modname, _vaddr, _reloc, bid = m.groups()
            idx = int(idx)
            bid = None if bid == "-" else bid
            maps[idx] = modname
            elf, status = resolver.resolve(modname, bid)
            elfs[idx] = elf
            mismatched[idx] = status.startswith("buildid-MISMATCH")
            emit(line.rstrip("\n"))
            if elf:
                extra = f"  elf={elf.path} symbols={len(elf.symbols)}"
                if mismatched[idx]:
                    extra += "  [BUILDID MISMATCH - 强制解析, 符号可能不准]"
                    mismatch_names.setdefault(modname, elf.path)
                emit(extra + "\n")
            else:
                emit(f"  elf=NOT-FOUND ({status})\n")
                missing.setdefault(modname, status)
            continue

        m = FRAME_RX.match(line) or FRAME_RX_UNKNOWN.match(line)
        if m:
            groups = m.groups()
            if m.re is FRAME_RX:
                depth, pc, _mod, off, mapidx, tgt = groups
                unknown_module = False
            else:
                depth, pc, tgt = groups
                off, mapidx, unknown_module = None, None, True

            # qbt -f already resolved this frame on the target -> keep it.
            if tgt and not re_resolve:
                name = tgt.split("+")[0]
                if name and name != "?":
                    frames["target"] += 1
                    named = demangle_frame(tgt, demangler)
                    if named != tgt:
                        # rewrite the bracket in place: "[_Znwm+0x1c]" ->
                        # "[operator new(unsigned long)+0x1c]"
                        line = line.rstrip().replace(f"[{tgt}]", f"[{named}]", 1) + "\n"
                    if aggregator is not None:
                        aggregator.frame(_mod, named)
                    emit(line)
                    continue

            suffix = ""
            resolved = None
            if (
                not unknown_module
                and off is not None
                and mapidx is not None
                and int(mapidx) in maps
            ):
                elf = elfs[int(mapidx)]
                if elf:
                    r = elf.lookup(int(off, 16))
                    if r:
                        resolved = f"{r[0]}+0x{r[1]:x}"
                        resolved = demangle_frame(resolved, demangler)
                        suffix = f" {resolved}"
                        frames["host"] += 1
                        if mismatched[int(mapidx)]:
                            suffix += " [buildid-mismatch]"
                            frames["mismatch"] += 1
                    else:
                        suffix = " ?"
                        frames["nosym"] += 1
                else:
                    suffix = " [no elf]"
                    frames["noelf"] += 1
            elif unknown_module:
                suffix = " [no module]"
                frames["noelf"] += 1
            if aggregator is not None:
                aggregator.frame(_mod if not unknown_module else None, resolved)
            emit(f"{line.rstrip()} ->{suffix}\n" if suffix else line)
            continue

        emit(line)

    if aggregator is not None:
        aggregator.end()
    _summary(missing, mismatch_names, frames)


def _summary(
    missing: dict[str, str], mismatch_names: dict[str, str], frames: dict[str, int]
) -> None:
    """Print unresolved-module summary to stderr (stdout stays pipeable)."""
    warns = []
    for mod, status in sorted(missing.items()):
        base = os.path.basename(mod)
        warns.append(
            f"  ELF 未找到: {mod} ({status}) — "
            f"可用 --lib 目录[:目录...] 指定存放它 (文件名 {base}) 的目录"
        )
    for mod, path in sorted(mismatch_names.items()):
        warns.append(
            f"  BUILDID 不匹配: {mod} — 已强制用 {path} 解析, 函数名可能不可靠"
        )
    if frames["noelf"]:
        warns.append(
            f"  {frames['noelf']} 帧因模块无 ELF 未解析 ([no elf]/[no module])"
        )
    if frames["mismatch"]:
        warns.append(
            f"  {frames['mismatch']} 帧来自 buildid 不匹配的模块 (结果仅供参考)"
        )
    if frames["target"]:
        warns.append(
            f"  {frames['target']} 帧已由 target 端解析, "
            "跳过 (--re-resolve 可强制重解析)"
        )
    if frames["host"]:
        warns.append(f"  {frames['host']} 帧由 host 端 ELF 解析")
    if not warns:
        return
    print("---- qbt_symbolize 提示 ----", file=sys.stderr)
    for w in warns:
        print(w, file=sys.stderr)


def main():
    ap = argparse.ArgumentParser(
        description="Resolve qbt backtrace output to function names"
    )
    ap.add_argument(
        "input",
        nargs="?",
        default="-",
        help="qbt output file or '-' for stdin (default)",
    )
    ap.add_argument(
        "--sdk",
        default=os.environ.get("QNX_HOME"),
        help="QNX SDP root (default $QNX_HOME)",
    )
    ap.add_argument(
        "--arch",
        default="aarch64le",
        help="target architecture dir under target/qnx/ (default aarch64le)",
    )
    ap.add_argument(
        "--lib",
        action="append",
        default=[],
        metavar="DIR[:DIR...]",
        help="directories to search for ELF files by module file name, including "
        "their subdirectories; several may be separated by ':' and '~' is "
        "expanded (repeatable)",
    )
    ap.add_argument(
        "--re-resolve",
        action="store_true",
        help="also re-resolve frames qbt -f already named on the target",
    )
    ap.add_argument(
        "--leaks",
        action="store_true",
        help="aggregate qmd leak records by allocation site "
        "(replaces the full dump output)",
    )
    ap.add_argument(
        "--top",
        type=int,
        default=20,
        metavar="N",
        help="with --leaks: show top N sites by bytes (default 20)",
    )
    ap.add_argument(
        "--stacks",
        action="store_true",
        help="with --leaks: also print a sample backtrace per site",
    )
    ap.add_argument(
        "--qmd-lib",
        default="libqmd.so",
        metavar="NAME",
        help="qmd library basename to skip when finding the caller "
        "(default libqmd.so)",
    )
    ap.add_argument(
        "--no-demangle",
        action="store_true",
        help="keep C++ names mangled (default: demangle with c++filt)",
    )
    args = ap.parse_args()

    for value in args.lib:
        if "=" in value:
            ap.error(
                f"--lib takes directories, not NAME=PATH (got {value!r}); "
                "name the directory that holds the ELF file"
            )

    resolver = ModuleResolver(args.sdk, args.arch, args.lib)
    stream = sys.stdin if args.input == "-" else open(args.input)
    demangler = Demangler(enabled=not args.no_demangle)
    if args.leaks:
        agg = LeakAggregator(qmd_lib=args.qmd_lib)
        symbolize(
            stream,
            resolver,
            re_resolve=args.re_resolve,
            aggregator=agg,
            quiet=True,
            demangler=demangler,
        )
        agg.report(top=args.top, stacks=args.stacks)
    else:
        symbolize(stream, resolver, re_resolve=args.re_resolve, demangler=demangler)


if __name__ == "__main__":
    main()
