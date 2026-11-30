from __future__ import annotations

import numpy as np
import pyarrow as pa

import capi  # noqa: F401  (declares the container read API the tests call)


def bits(a: np.ndarray) -> np.ndarray:
    """View floats as unsigned integers so NaN payloads and -0.0 compare exactly."""
    a = np.ascontiguousarray(a)
    if a.dtype.kind == "f":
        return a.view(f"u{a.dtype.itemsize}")
    return a.view(np.int64) if a.dtype.kind in "mM" else a  # NaT == NaT


def assert_arrays_identical(got: np.ndarray, want: np.ndarray, what: str = "") -> None:
    assert got.dtype == want.dtype, f"{what}: dtype {got.dtype} != {want.dtype}"
    assert got.shape == want.shape, f"{what}: shape {got.shape} != {want.shape}"
    if want.dtype == object:
        assert got.tolist() == want.tolist(), what
    else:
        assert np.array_equal(bits(got), bits(want)), f"{what}: values differ"


def assert_tables_identical(got: pa.Table, want: pa.Table) -> None:
    """Same column names and order, same Arrow types, same nulls, same values bit for bit."""
    assert got.column_names == want.column_names
    assert got.num_rows == want.num_rows
    for name in want.column_names:
        g, w = got[name].combine_chunks(), want[name].combine_chunks()
        assert g.type == w.type, f"{name}: type {g.type} != {w.type}"
        assert g.null_count == w.null_count, f"{name}: null count {g.null_count} != {w.null_count}"
        if w.null_count:
            assert g.is_null().equals(w.is_null()), f"{name}: null positions differ"
        if pa.types.is_floating(w.type):
            zero = pa.scalar(0, type=w.type)
            gv = g.fill_null(zero).to_numpy(zero_copy_only=False)
            wv = w.fill_null(zero).to_numpy(zero_copy_only=False)
            assert np.array_equal(bits(gv), bits(wv)), f"{name}: float bits differ"
        else:
            assert g.equals(w), f"{name}: values differ"
