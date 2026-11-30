"""Replay arrays (docs/replay.md): widths chosen per block, batches of 8 rows that repeat a level or empty the best
in their middle, snapshots, crossed and empty books. Each case is replayed by the core's stepping helper and by
the rig's independent loop (book_rig.check_replay), against the naive book, and by the inline step of aura.h built
as C and as C++ (book_rig.check_step)."""
from __future__ import annotations

import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))

import aura  # noqa: E402

import book_gen as G  # noqa: E402
import book_naive as N  # noqa: E402
import book_rig as R  # noqa: E402


def _case(rows, block_size=1 << 16, snapshot=False):
    t, s, p, q = (np.array(c, np.int64) for c in zip(*[r[:4] for r in rows]))
    tab = {"t": t, "s": s.astype(np.int8), "p": p, "q": q}
    kw = {"ts": "t", "side": "s", "price": "p", "qty": "q", "block_size": block_size, "snapshot": False}
    if snapshot:
        tab["f"] = np.array([r[4] for r in rows], np.bool_)
        kw["snapshot"] = "f"
    msgs, starts = N.messages_from_rows(t.tolist(), s.tolist(), p.tolist(), q.tolist(),
                                        tab["f"].tolist() if snapshot else None)
    return G.Case(-7, "flat", tab, kw, 0, 0, msgs, starts, {})


def _check(case, tmp_path, name):
    path = tmp_path / f"{name}.aura"
    R.write_case(case, path)
    with R.CoreFile(path) as f:
        R.check_replay(case, path, f)
        rows = R.check_step(f, path, name)
        assert rows is None or rows == sum(len(ev) for _, ev in case.messages)
    return aura.read(path, replay=True)


def test_widths_follow_the_block(tmp_path):
    """A block with more than 65,536 levels gets 32-bit indexes, a block with a size above 2^32 - 1 64-bit sizes,
    the others 16 and 32 bits"""
    rng = np.random.default_rng(5)
    rows = [(1, 0, 10_000_000 - k, 1 + k % 7) for k in range(70_000)]        # 70,000 bid levels in one message
    rows += [(2, 0, 10_000_000 - k, 0) for k in range(70_000)]               # ... gone again
    rows += [(3 + k, 1, 10_000_001 + int(rng.integers(0, 50)), int(rng.integers(0, 9))) for k in range(5000)]
    rows += [(9000 + k, int(k & 1), 5_000_000 + 2 * k + (k & 1), (1 << 33) + k) for k in range(3000)]
    rep = _check(_case(rows, block_size=4096), tmp_path, "widths")
    iw = [b["index"].dtype.itemsize for b in rep["blocks"]]
    sw = [b["size"].dtype.itemsize for b in rep["blocks"]]
    assert 4 in iw and 2 in iw, iw
    assert 8 in sw and 4 in sw, sw


def test_batches_repeat_levels_and_empty_the_best(tmp_path):
    """Few prices and many zeros: rows of a batch of 8 hit one level twice, empty the best in the middle of a
    batch and refill it in the same batch; both sides run empty; crossed prices"""
    rng = np.random.default_rng(11)
    rows = []
    for k in range(20_000):
        side = int(rng.integers(0, 2))
        px = 100 + int(rng.integers(-4, 5))                                   # bids and asks share prices: crossed
        q = 0 if rng.random() < 0.4 else int(rng.integers(1, 4))
        rows.append((k // int(rng.integers(1, 12)), side, px, q))
    rows.sort(key=lambda r: r[0])
    _check(_case(rows, block_size=700), tmp_path, "batches")


def test_snapshots_relist_and_change(tmp_path):
    """Snapshot messages that relist the levels of the one before (no clears), that drop levels (clears) and empty
    snapshots, mixed with updates"""
    rng = np.random.default_rng(3)
    rows, t = [], 0
    for m in range(3000):
        t += 1
        if m % 5 == 4:                                                         # an update between snapshots
            rows.append((t, int(rng.integers(0, 2)), 100 + int(rng.integers(-6, 7)), int(rng.integers(0, 3)), False))
            continue
        n = 0 if m % 97 == 0 else 3 + (m // 50) % 3                            # same level count for 50 messages
        for side in (0, 1):
            for j in range(n):
                sh = (m // 7) % 2                                              # the same count, other levels
                px = (99 - j - sh) if side == 0 else (101 + j + sh)
                rows.append((t, side, px, 1 + int(rng.integers(0, 5)), True))
    _check(_case(rows, block_size=512, snapshot=True), tmp_path, "snapshots")


def test_message_columns_only_when_asked(tmp_path):
    """aura_file_read_replay decodes the message columns only with AURA_REPLAY_GROUP_COLUMNS; the arrays are the same
    either way (snapshot clears included: the snapshot flags are decoded without the flag); unknown flags refused"""
    import ctypes
    from aura import _core as C
    rng = np.random.default_rng(9)
    rows, t = [], 0
    for m in range(2000):
        t += 1
        snap = m % 9 == 0
        for side in (0, 1):
            for j in range(1 + int(rng.integers(0, 4))):
                px = (99 - j) if side == 0 else (101 + j)
                rows.append((t, side, px + int(rng.integers(0, 3)) * (1 if side else -1), int(rng.integers(0, 4)), snap))
    case = _case(rows, block_size=1024, snapshot=True)
    path = tmp_path / "flags.aura"
    R.write_case(case, path)
    with R.CoreFile(path) as f:
        lib = f.lib
        reps = []
        for flags in (0, C.AURA_REPLAY_GROUP_COLUMNS):
            rp = ctypes.c_void_p()
            assert lib.aura_file_read_replay(f.ptr, 0, f.nblocks, 1, 1, flags, ctypes.byref(rp)) == 0
            cols = [lib.aura_replay_group_column(rp, i, None) for i in range(4)]
            blocks = []
            for b in range(lib.aura_replay_num_blocks(rp)):
                o = lib.aura_replay_block(rp, b).contents
                iw, sw = o.index_width // 8, o.size_width // 8
                blocks.append((ctypes.string_at(o.index, o.rows * iw), ctypes.string_at(o.size, o.rows * sw),
                               ctypes.string_at(o.start, o.levels * sw), o.clears,
                               ctypes.string_at(o.clear_index, 4 * o.clears) if o.clears else b""))
            reps.append((cols, blocks))
            lib.aura_replay_free(rp)
        assert all(c is None for c in reps[0][0]), reps[0][0]
        assert any(c is not None for c in reps[1][0])
        assert reps[0][1] == reps[1][1]
        assert sum(b[3] for b in reps[0][1]) > 0, "the case has no clears"
        rp = ctypes.c_void_p()
        assert lib.aura_file_read_replay(f.ptr, 0, f.nblocks, 1, 1, 0x2, ctypes.byref(rp)) == -1  # AURA_ERR_ARGS
        R.check_replay(case, path, f)
