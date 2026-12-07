"""Unit tests for qnx_ftrace/qnx_ftrace.py.

Uses unittest, so it runs with or without pytest:

    make test-unit                              # from the repository root
    python3 tests/qnx_ftrace/test_qnx_ftrace.py
"""

import importlib.util
import struct
import sys
import unittest
from pathlib import Path

spec = importlib.util.spec_from_file_location(
    "qnx_ftrace", Path(__file__).resolve().parents[2] / "qnx_ftrace" / "qnx_ftrace.py"
)
qf = importlib.util.module_from_spec(spec)
sys.modules["qnx_ftrace"] = qf  # required for @dataclass processing
spec.loader.exec_module(qf)


def make_kev(
    events: list[tuple], cycles_per_sec: int = 62500000, syspage_len: int = 0
) -> bytes:
    """Build a synthetic .kev. events: (cpu, cls, ev, ts_low, words, wide)."""
    header = (
        f"TRACE_HEADER_BEGIN::TRACE_CYCLES_PER_SEC::{cycles_per_sec}"
        f"TRACE_CPU_NUM::2TRACE_NODENAME::test"
        f"TRACE_SYS_RELEASE::8.0.0TRACE_SYSPAGE_LEN::{syspage_len}"
        f"TRACE_HEADER_END::"
    ).encode()
    out = bytearray(header)
    out += b"\x00" * syspage_len
    for cpu, cls, ev, ts_low, words, wide in events:
        hdr = (cpu << 24) | (cls << 10) | ev
        if not wide:
            assert len(words) == 2
            out += struct.pack("<IIII", hdr, ts_low, words[0], words[1])
        else:
            # CB slot then (len(words)//2 - 1) CC slots then CE slot
            chunks = [words[i : i + 2] for i in range(0, len(words), 2)]
            marks = [1] + [2] * (len(chunks) - 2) + [3]
            for mark, chunk in zip(marks, chunks, strict=True):
                out += struct.pack(
                    "<IIII",
                    (mark << 30) | hdr,
                    ts_low,
                    chunk[0],
                    chunk[1] if len(chunk) > 1 else 0,
                )
    return bytes(out)


def strwords(s: str) -> list[int]:
    raw = s.encode() + b"\x00"
    raw += b"\x00" * ((-len(raw)) % 8)
    return list(struct.unpack(f"<{len(raw)//4}I", raw))


def parse(data: bytes) -> qf.SchedReconstructor:
    info, off = qf.parse_header(data)
    rec = qf.SchedReconstructor()
    for ev in qf.iter_events(data, off + int(info["SYSPAGE_LEN"])):
        rec.feed(ev)
    return rec


class TestHeader(unittest.TestCase):
    def test_parses_keys_and_offset(self):
        data = make_kev([(0, 4, 1, 100, (1, 1, 10, 2), True)])
        info, off = qf.parse_header(data)
        assert info["CYCLES_PER_SEC"] == "62500000"
        assert info["SYSPAGE_LEN"] == "0"
        assert data[off:].startswith(struct.pack("<I", (1 << 30) | (4 << 10) | 1))

    def test_rejects_non_kev(self):
        with self.assertRaises(ValueError):
            qf.parse_header(b"hello world")


class TestEvents(unittest.TestCase):
    def test_wide_thread_event_payload(self):
        # THRUNNING (state 1) wide: pid, tid, prio, policy
        data = make_kev([(0, 4, 1, 100, (77, 3, 10, 2), True)])
        rec = parse(data)
        assert len(rec.switches) == 1
        nxt = rec.switches[0].next
        assert (nxt.pid, nxt.tid, nxt.prio, nxt.policy) == (77, 3, 10, 2)

    def test_timestamp_msb_from_time_event(self):
        # CONTROL TIME (cls=1, ev=1): d0=lsb, d1=msb
        data = make_kev(
            [
                (0, 1, 1, 0xAB, (0x11, 0xAB), False),  # ts = 0x11_000000AB
                (0, 4, 1, 0xCD, (1, 1, 0, 0), True),
            ]
        )
        rec = parse(data)
        assert rec.switches[0].ts == 0x11000000CD

    def test_cycle_wrap_detected(self):
        # TIME at 0x1_FFFF0000, then event with lsb past 32-bit wrap
        data = make_kev(
            [
                (0, 1, 1, 0xFFFF0000, (0x1, 0xFFFF0000), False),
                (0, 4, 1, 0x100, (1, 1, 0, 0), True),
            ]
        )
        rec = parse(data)
        assert rec.switches[0].ts == 0x200000100

    def test_thread_name_decode(self):
        # PROCTHREAD_NAME (0x140) wide: pid, tid, string
        data = make_kev([(0, 4, 0x140, 5, [42, 7] + strwords("worker"), True)])
        rec = parse(data)
        assert rec.thread_names[(42, 7)] == "worker"

    def test_proc_name_from_path(self):
        # PROCCREATE_NAME (0xc0): word1 = pid, then path string
        data = make_kev([(0, 4, 0xC0, 5, [0, 42] + strwords("/bin/io-pkt"), True)])
        rec = parse(data)
        assert rec.proc_names[42] == "io-pkt"


class TestSchedReconstruction(unittest.TestCase):
    def test_switch_pair_with_blocking_state(self):
        evs = [
            (0, 4, 1, 10, (1, 1, 0, 1), True),  # tid1 runs
            (0, 4, 5, 20, (1, 1, 0, 1), True),  # tid1 blocks (receive)
            (0, 4, 1, 30, (1, 2, 5, 2), True),  # tid2 runs
        ]
        rec = parse(make_kev(evs))
        assert len(rec.switches) == 2
        s = rec.switches[1]
        assert (s.prev.pid, s.prev.tid) == (1, 1)
        assert (s.next.pid, s.next.tid) == (1, 2)
        assert s.prev_state == ("S", "receive")

    def test_preemption_state(self):
        evs = [
            (0, 4, 1, 10, (1, 1, 0, 1), True),
            (0, 4, 2, 20, (1, 1, 0, 1), True),  # tid1 READY -> preempted
            (0, 4, 1, 30, (9, 9, 63, 8), True),  # other thread runs
        ]
        rec = parse(make_kev(evs))
        assert rec.switches[1].prev_state == ("R", "preempted")

    def test_dedup_same_thread_running(self):
        evs = [
            (0, 4, 1, 10, (1, 1, 0, 1), True),
            (0, 4, 1, 15, (1, 1, 0, 1), True),  # same thread re-RUNNING
            (0, 4, 1, 30, (1, 2, 0, 1), True),
        ]
        rec = parse(make_kev(evs))
        assert len(rec.switches) == 2  # no phantom switch at t=15

    def test_per_cpu_independent(self):
        evs = [
            (0, 4, 1, 10, (1, 1, 0, 1), True),
            (1, 4, 1, 11, (1, 2, 0, 1), True),  # other CPU, own timeline
        ]
        rec = parse(make_kev(evs))
        assert len(rec.switches) == 2
        assert rec.switches[0].cpu == 0 and rec.switches[1].cpu == 1

    def test_wakeup_recorded(self):
        evs = [
            (0, 4, 1, 10, (1, 1, 0, 1), True),
            (0, 4, 2, 20, (5, 5, 12, 2), True),  # non-running thread READY
        ]
        rec = parse(make_kev(evs))
        assert len(rec.wakeups) == 1
        assert rec.wakeups[0].thread.tid == 5

    def test_dead_thread_state(self):
        evs = [
            (0, 4, 1, 10, (1, 1, 0, 1), True),
            (0, 4, 0, 20, (1, 1, 0, 1), True),  # tid1 dies (STATE_DEAD)
            (0, 4, 1, 30, (1, 2, 0, 1), True),
        ]
        rec = parse(make_kev(evs))
        assert rec.switches[1].prev_state == ("X", "dead")


class TestReportFormat(unittest.TestCase):
    def test_report_lines(self):
        evs = [
            (0, 4, 0x140, 5, [1, 1] + strwords("idle_cpu_0"), True),
            (0, 4, 1, 100, (1, 1, 0, 1), True),
            (0, 4, 5, 200, (1, 1, 0, 1), True),
            (0, 4, 1, 300, (1, 2, 55, 1), True),
        ]
        rec = parse(make_kev(evs))
        args = qf.build_arg_parser().parse_args(["x.kev"])
        report = qf.format_report(
            rec,
            {
                "NODENAME": "t",
                "CPU_NUM": "1",
                "SYS_RELEASE": "8.0.0",
                "CYCLES_PER_SEC": "62500000",
            },
            args,
        )
        assert "sched_switch" in report
        assert "prev_state=S (receive)" in report
        assert "next_comm=idle_cpu_0" in report or "next_comm=pid1" in report
        assert "swapper" in report  # first switch has synthetic swapper prev

    def test_pid_filter(self):
        evs = [
            (0, 4, 1, 10, (1, 1, 0, 1), True),
            (0, 4, 5, 20, (1, 1, 0, 1), True),
            (0, 4, 1, 30, (2, 2, 0, 1), True),  # pid 2 runs
        ]
        rec = parse(make_kev(evs))
        args = qf.build_arg_parser().parse_args(["x.kev", "--pid", "2"])
        report = qf.format_report(rec, {"CYCLES_PER_SEC": "62500000"}, args)
        assert report.count("sched_switch") == 2  # header + 1 filtered line


if __name__ == "__main__":
    unittest.main()
