#!/usr/bin/env python3
"""qnx_ftrace.py - QNX kernel trace (.kev) -> Linux ftrace style scheduling report.

Reads a .kev file produced by QNX `tracelogger` (wide mode recommended,
i.e. `tracelogger -w ...`), reconstructs per-CPU thread scheduling from the
THREAD class events, and prints sched_switch lines in the style of the
Linux kernel ftrace / trace-cmd report format.

QNX -> ftrace mapping:
  THREAD:THRUNNING        -> sched_switch (next thread)
  THREAD:<blocking state> -> sched_switch (prev thread, prev_state)
  PROCESS:PROCTHREAD_NAME -> comm names (per (pid,tid))
  PROCESS:PROCCREATE_NAME -> process names (per pid)

.kev binary format (reverse-engineered against SDK sys/trace.h and verified
on QNX SDP 8.0 aarch64le target output):
  <text header TRACE_KEY::VALUE... TRACE_HEADER_END::>
  <syspage blob, SYSPAGE_LEN bytes>
  <16-byte slots, contiguous; each slot: u32 header, u32 d0/d1/d2>
    header bits: [31:30] struct marker (0=S simple, 1=CB combine-begin,
                  2=CC combine-continue, 3=CE combine-end)
                [29:24] CPU number
                [14:10] class (4 = process/thread)
                [ 9: 0] event
    simple slot: d0=timestamp_lsb, (d1,d2)=payload
    combine:     CB..CE slots chained, payload = (d1,d2) of each slot;
                 wide THREAD events = [pid, tid, prio, policy]
    CONTROL:TIME event (class 1, event 1): d1 = timestamp msb
    CONTROL:BUFFEREND (event 4): payload = 0xe6e6e6e6 cookie

Usage:
  qnx_ftrace.py <trace.kev> [--cpu N] [--pid PID] [--tid TID]
                [--last SECONDS] [--wakeup] [-o OUTFILE]
"""

from __future__ import annotations

import argparse
import re
import struct
import sys
from collections.abc import Iterator
from dataclasses import dataclass

# ---------------------------------------------------------------------------
# Constants (from SDK sys/trace.h, sys/states.h)
# ---------------------------------------------------------------------------

CLASS_CONTROL = 1
CLASS_PR_TH = 4  # process/thread class

# CONTROL events
EV_TIME = 1
EV_BUFFER = 2
EV_BUFFEREND = 4
EV_DROPPED = 8

# process/thread class events: event number -> meaning
# ev < 64: thread state change (state value); see STATE_LETTERS below
EV_PROCCREATE = 0x40
EV_PROCDESTROY = 0x80
EV_PROCCREATE_NAME = 0xC0
EV_PROCDESTROY_NAME = 0x100
EV_PROCTHREAD_NAME = 0x140
STATE_MAX = 63  # ev == state + STATE_MAX marks virtual-thread create/destroy

# thread states (sys/states.h) -> (ftrace prev_state letter, annotation)
STATE_LETTERS: dict[int, tuple[str, str]] = {
    0: ("X", "dead"),  # STATE_DEAD
    1: ("R", "running"),  # STATE_RUNNING
    2: ("R", "preempted"),  # STATE_READY
    3: ("T", "stopped"),  # STATE_STOPPED
    4: ("S", "send"),  # STATE_SEND
    5: ("S", "receive"),  # STATE_RECEIVE
    6: ("S", "reply"),  # STATE_REPLY
    7: ("S", "mq_send"),  # STATE_MQ_SEND
    8: ("S", "mq_receive"),  # STATE_MQ_RECEIVE
    9: ("D", "waitpage"),  # STATE_WAITPAGE
    10: ("S", "sigsuspend"),  # STATE_SIGSUSPEND
    11: ("S", "sigwaitinfo"),  # STATE_SIGWAITINFO
    12: ("S", "sleep"),  # STATE_NANOSLEEP
    13: ("S", "mutex"),  # STATE_MUTEX
    14: ("S", "condvar"),  # STATE_CONDVAR
    15: ("S", "join"),  # STATE_JOIN
    16: ("D", "intr"),  # STATE_INTR
    17: ("S", "sem"),  # STATE_SEM
    18: ("S", "waitctx"),  # STATE_WAITCTX
    19: ("S", "rwlock_read"),  # STATE_RWLOCK_READ
    20: ("S", "rwlock_write"),  # STATE_RWLOCK_WRITE
    21: ("S", "barrier"),  # STATE_BARRIER
    22: ("S", "pipe"),  # STATE_PIPE
    24: ("", "create"),  # STATE_CREATE (not an out-state)
    25: ("X", "destroyed"),  # STATE_DESTROY
    26: ("S", "muon_mutex"),  # STATE_MUON_MUTEX
    27: ("S", "tracebuffer"),  # STATE_TRACEBUFFER
    28: ("S", "intr_attach_ev"),  # STATE_INTR_ATTACH_EV
    29: ("S", "timer_delegate"),  # STATE_TIMER_DELEGATE
    30: ("S", "send_notify"),  # STATE_SEND_NOTIFY
}

# QNX scheduling policies (SDK sched.h; NOT the Linux numbering)
SCHED_POLICIES: dict[int, str] = {
    0: "SCHED_NOCHANGE",
    1: "SCHED_FIFO",
    2: "SCHED_RR",
    3: "SCHED_OTHER",
    4: "SCHED_SPORADIC",
    8: "SCHED_HIGH_PRIORITY_IST",
    9: "SCHED_OFFLINING",
}

TRACE_COOKIE = 0xE6E6E6E6
WRAP_THRESHOLD = 0x80000000  # 32-bit cycle wrap detection

# ---------------------------------------------------------------------------
# Data structures
# ---------------------------------------------------------------------------


@dataclass(frozen=True)
class Event:
    """One decoded trace event."""

    ts: int  # full 64-bit cycle timestamp
    cpu: int
    cls: int  # class number
    ev: int  # event number within class
    words: tuple[int, ...]  # payload words (d1,d2 of each slot)
    wide: bool  # True if from a combine (CB..CE) sequence


@dataclass(frozen=True)
class ThreadId:
    pid: int
    tid: int


@dataclass(frozen=True)
class ThreadCtx:
    pid: int
    tid: int
    prio: int | None
    policy: int | None


@dataclass(frozen=True)
class Switch:
    ts: int
    cpu: int
    prev: ThreadCtx | None  # None before the first running thread
    prev_state: tuple[str, str]  # (letter, annotation)
    next: ThreadCtx


@dataclass(frozen=True)
class Wakeup:
    ts: int
    cpu: int
    thread: ThreadCtx


# ---------------------------------------------------------------------------
# .kev parsing
# ---------------------------------------------------------------------------


def parse_header(data: bytes) -> tuple[dict[str, str], int]:
    """Parse the text header; return (info, offset of binary stream)."""
    keys = [
        (m.group(1).decode(), m.end())
        for m in re.finditer(rb"TRACE_([A-Z_0-9]+)::", data)
    ]
    info: dict[str, str] = {}
    for i, (key, start) in enumerate(keys):
        end = (
            keys[i + 1][1] - len(keys[i + 1][0]) - len("TRACE_::")
            if i + 1 < len(keys)
            else len(data)
        )
        value = data[start:end].decode(errors="replace")
        if key != "HEADER_END":
            info[key] = value.strip()
    if "HEADER_END" not in [k for k, _ in keys]:
        raise ValueError("not a QNX .kev file (no TRACE_HEADER_END)")
    binoff = keys[-1][1]  # right after HEADER_END::
    return info, binoff


def _decode_string(words: tuple[int, ...]) -> str:
    """Decode a NUL-terminated little-endian string from payload words."""
    raw = struct.pack(f"<{len(words)}I", *words)
    return raw.split(b"\x00", 1)[0].decode(errors="replace")


def iter_events(data: bytes, offset: int) -> Iterator[Event]:
    """Yield decoded events from the 16-byte slot stream at *offset*."""
    n = (len(data) - offset) // 16
    ts_hi = 0
    last_ts = 0
    i = 0
    while i < n:
        hdr, d0, d1, d2 = struct.unpack_from("<IIII", data, offset + i * 16)
        cls = (hdr >> 10) & 0x1F
        ev = hdr & 0x3FF
        cpu = (hdr >> 24) & 0x3F
        smark = (hdr >> 30) & 0x3
        if smark == 2:  # stray CC without CB - skip defensively
            i += 1
            continue
        words: list[int] = []
        wide = smark != 0
        while True:
            words.extend((d1, d2))
            if smark in (0, 3):
                break
            i += 1
            if i >= n:
                return
            hdr, d0, d1, d2 = struct.unpack_from("<IIII", data, offset + i * 16)
            if ((hdr >> 10) & 0x1F) != cls or (hdr & 0x3FF) != ev:
                # malformed combine; emit what we have
                break
            smark = (hdr >> 30) & 0x3
        i += 1
        # timestamp: lsb in d0 of the first slot; CONTROL:TIME carries msb
        if cls == CLASS_CONTROL and ev == EV_TIME:
            ts_hi = d1
        ts = (ts_hi << 32) | d0
        if ts + WRAP_THRESHOLD < last_ts:  # 32-bit lsb wrapped
            ts_hi += 1
            ts = (ts_hi << 32) | d0
        last_ts = ts
        yield Event(ts=ts, cpu=cpu, cls=cls, ev=ev, words=tuple(words), wide=wide)


# ---------------------------------------------------------------------------
# Decoding of process/thread class events
# ---------------------------------------------------------------------------


def thread_ctx(ev: Event) -> ThreadCtx | None:
    """Decode a thread state event payload into a ThreadCtx."""
    if len(ev.words) >= 4:  # wide: pid, tid, prio, policy
        pid, tid, prio, policy = ev.words[:4]
        return ThreadCtx(pid, tid, prio, policy)
    if len(ev.words) >= 2:  # fast: pid, tid only
        return ThreadCtx(ev.words[0], ev.words[1], None, None)
    return None


# ---------------------------------------------------------------------------
# Scheduling reconstruction
# ---------------------------------------------------------------------------


class SchedReconstructor:
    """Rebuild sched_switch records from a per-CPU ordered event stream."""

    def __init__(self) -> None:
        self.proc_names: dict[int, str] = {}
        self.thread_names: dict[tuple[int, int], str] = {}
        self.switches: list[Switch] = []
        self.wakeups: list[Wakeup] = []
        self.dropped_events = 0
        self._current: dict[int, ThreadCtx | None] = {}
        self._out_state: dict[int, tuple[str, str]] = {}

    def feed(self, ev: Event) -> None:
        """Process one event (any class)."""
        if ev.cls == CLASS_CONTROL:
            if ev.ev == EV_DROPPED:
                self.dropped_events += 1
            return
        if ev.cls != CLASS_PR_TH:
            return
        if ev.ev >= EV_PROCCREATE:  # process-level events
            self._feed_process(ev)
            return
        state = ev.ev if ev.ev < STATE_MAX else ev.ev - STATE_MAX
        ctx = thread_ctx(ev)
        if ctx is None:
            return
        if state == 1:  # STATE_RUNNING: this thread is now on the CPU
            cur = self._current.get(ev.cpu)
            if cur is not None and (cur.pid, cur.tid) == (ctx.pid, ctx.tid):
                return  # already running (spurious)
            out = self._out_state.get(ev.cpu, ("R", "preempted"))
            self.switches.append(Switch(ev.ts, ev.cpu, cur, out, ctx))
            self._current[ev.cpu] = ctx
            self._out_state.pop(ev.cpu, None)
        elif state == 2:  # STATE_READY: thread became runnable
            cur = self._current.get(ev.cpu)
            if cur is not None and (cur.pid, cur.tid) == (ctx.pid, ctx.tid):
                self._out_state[ev.cpu] = ("R", "preempted")
            else:
                self.wakeups.append(Wakeup(ev.ts, ev.cpu, ctx))
        else:  # blocking/exit state of the running thread
            cur = self._current.get(ev.cpu)
            if cur is not None and (cur.pid, cur.tid) == (ctx.pid, ctx.tid):
                self._out_state[ev.cpu] = STATE_LETTERS.get(
                    state, ("S", f"state{state}")
                )

    def _feed_process(self, ev: Event) -> None:
        if ev.ev == EV_PROCTHREAD_NAME and len(ev.words) >= 2:
            pid, tid = ev.words[0], ev.words[1]
            self.thread_names[(pid, tid)] = _decode_string(ev.words[2:])
        elif ev.ev == EV_PROCCREATE_NAME and len(ev.words) >= 2:
            pid = ev.words[1]
            path = _decode_string(ev.words[2:])
            self.proc_names[pid] = path.rsplit("/", 1)[-1] or path

    # -- naming -----------------------------------------------------------

    def comm(self, pid: int, tid: int) -> str:
        """ftrace-style comm: thread name, else process name, else pidNNN."""
        name = self.thread_names.get((pid, tid))
        if name:
            return name
        name = self.proc_names.get(pid)
        if name:
            return name
        return f"pid{pid}"


# ---------------------------------------------------------------------------
# Report formatting
# ---------------------------------------------------------------------------


def fmt_ts(ts: int, t0: int, cycles_per_sec: int) -> str:
    secs = (ts - t0) / cycles_per_sec
    return f"{secs:.6f}"


def policy_str(policy: int | None) -> str:
    if policy is None:
        return "-"
    return SCHED_POLICIES.get(policy, str(policy))


def prio_str(prio: int | None) -> str:
    return "-" if prio is None else str(prio)


def format_report(
    rec: SchedReconstructor, info: dict[str, str], args: argparse.Namespace
) -> str:
    """Render the ftrace-style report."""
    cycles_per_sec = int(info.get("CYCLES_PER_SEC", "0") or 1) or 1
    cpus = {s.cpu for s in rec.switches} | {w.cpu for w in rec.wakeups}
    t0 = min([s.ts for s in rec.switches] + [w.ts for w in rec.wakeups], default=0)
    t_end = max([s.ts for s in rec.switches] + [w.ts for w in rec.wakeups], default=0)

    def want(s: Switch) -> bool:
        if args.cpu is not None and s.cpu != args.cpu:
            return False
        if args.pid is not None and not any(
            t is not None and t.pid == args.pid for t in (s.prev, s.next)
        ):
            return False
        if args.tid is not None and not any(
            t is not None and t.tid == args.tid for t in (s.prev, s.next)
        ):
            return False
        if args.last is not None and (t_end - s.ts) / cycles_per_sec > args.last:
            return False
        return True

    def want_wakeup(w: Wakeup) -> bool:
        if not args.wakeup:
            return False
        if args.cpu is not None and w.cpu != args.cpu:
            return False
        if args.pid is not None and w.thread.pid != args.pid:
            return False
        if args.tid is not None and w.thread.tid != args.tid:
            return False
        return True

    lines: list[str] = []
    lines.append(
        "# tracer: sched (QNX SDP " f"{info.get('SYS_RELEASE', '?')} kernel trace)"
    )
    lines.append(
        f"# node: {info.get('NODENAME', '?')}  "
        f"cpus: {info.get('CPU_NUM', '?')}  "
        f"clock: {cycles_per_sec} Hz"
    )
    if info.get("TRACELOGGER_ARGS"):
        lines.append(f"# capture: {info['TRACELOGGER_ARGS'].strip()}")
    lines.append(
        f"# sched_switch entries: {len(rec.switches)}"
        + (f"  sched_wakeup entries: {len(rec.wakeups)}" if args.wakeup else "")
    )
    if rec.dropped_events:
        lines.append(
            f"# WARNING: {rec.dropped_events} dropped events "
            "were reported by the kernel"
        )
    lines.append("#")

    # merge switches and wakeups, globally sorted by timestamp
    merged = [(s.ts, 0, s) for s in rec.switches if want(s)]
    merged += [(w.ts, 1, w) for w in rec.wakeups if want_wakeup(w)]
    merged.sort(key=lambda x: (x[0], x[1]))
    cpu_w = max(1, len(str(max(cpus, default=0))))

    for ts, kind, item in merged:
        tstr = fmt_ts(ts, t0, cycles_per_sec)
        if kind == 1:  # wakeup
            w = item  # type: Wakeup
            label = f"{rec.comm(w.thread.pid, w.thread.tid)}-{w.thread.tid}"
            lines.append(
                f"{label:>24} [{w.cpu:0{cpu_w}d}] {tstr:>14}: "
                f"sched_wakeup: comm={label.rsplit('-', 1)[0]} "
                f"pid={w.thread.tid} prio={prio_str(w.thread.prio)} "
                f"target_cpu={w.cpu}"
            )
            continue
        s = item  # type: Switch
        n_label = f"{rec.comm(s.next.pid, s.next.tid)}-{s.next.tid}"
        if s.prev is None:
            lines.append(
                f"{n_label:>24} [{s.cpu:0{cpu_w}d}] {tstr:>14}: "
                f"sched_switch: prev_comm=swapper prev_pid=0 prev_state=R "
                f"==> next_comm={rec.comm(s.next.pid, s.next.tid)} "
                f"next_pid={s.next.pid} next_tid={s.next.tid} "
                f"next_prio={prio_str(s.next.prio)} "
                f"next_policy={policy_str(s.next.policy)}"
            )
            continue
        p_label = f"{rec.comm(s.prev.pid, s.prev.tid)}-{s.prev.tid}"
        letter, note = s.prev_state
        lines.append(
            f"{p_label:>24} [{s.cpu:0{cpu_w}d}] {tstr:>14}: "
            f"sched_switch: prev_comm={rec.comm(s.prev.pid, s.prev.tid)} "
            f"prev_pid={s.prev.pid} prev_tid={s.prev.tid} "
            f"prev_prio={prio_str(s.prev.prio)} "
            f"prev_state={letter} ({note}) "
            f"==> next_comm={rec.comm(s.next.pid, s.next.tid)} "
            f"next_pid={s.next.pid} next_tid={s.next.tid} "
            f"next_prio={prio_str(s.next.prio)} "
            f"next_policy={policy_str(s.next.policy)}"
        )
    return "\n".join(lines) + "\n"


# ---------------------------------------------------------------------------
# Entry point
# ---------------------------------------------------------------------------


def build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        description="QNX .kev -> ftrace-style scheduling report "
        "(capture with: tracelogger -w -s <sec> -f <file.kev>)"
    )
    p.add_argument("kev", help="trace file produced by tracelogger")
    p.add_argument("--cpu", type=int, help="show only this CPU")
    p.add_argument("--pid", type=int, help="only switches involving this pid")
    p.add_argument("--tid", type=int, help="only switches involving this tid")
    p.add_argument(
        "--last",
        type=float,
        metavar="SECONDS",
        help="only the last N seconds of the trace",
    )
    p.add_argument(
        "--wakeup",
        action="store_true",
        help="also emit sched_wakeup lines (STATE_READY events)",
    )
    p.add_argument("-o", "--output", help="write report to file (default " "stdout)")
    return p


def main(argv: list[str] | None = None) -> int:
    args = build_arg_parser().parse_args(argv)
    try:
        data = open(args.kev, "rb").read()
        info, binoff = parse_header(data)
    except (OSError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    syspage_len = int(info.get("SYSPAGE_LEN", "0") or 0)
    rec = SchedReconstructor()
    for ev in iter_events(data, binoff + syspage_len):
        rec.feed(ev)
    if not rec.switches:
        print(
            "error: no THREAD scheduling events found - was the trace "
            "captured with the THREAD class enabled?",
            file=sys.stderr,
        )
        return 1
    report = format_report(rec, info, args)
    if args.output:
        with open(args.output, "w") as fh:
            fh.write(report)
        print(
            f"{len(rec.switches)} sched_switch entries -> {args.output}",
            file=sys.stderr,
        )
    else:
        try:
            sys.stdout.write(report)
        except BrokenPipeError:
            return 0
    return 0


if __name__ == "__main__":
    sys.exit(main())
