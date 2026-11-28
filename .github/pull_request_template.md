## What and why

<!-- What this changes and why. Link the issue it fixes ("Fixes #N"). -->

## Checklist

- [ ] Every fix has a test that fails without it. Round-trip tests compare values bit for bit, and
      types, nulls and column order as well.
- [ ] If this changes what the writer puts in a file or what the reader accepts: `docs/SPEC.md` is
      updated in the same commit, files written by `main` still read correctly, and `AURA_VERSION` is
      raised if old readers could misread the new files.
- [ ] The reader still trusts nothing it reads from a file: lengths, counts and offsets are checked
      before use.
- [ ] `cargo fmt --all --check`, `cargo clippy --all-targets -- -D warnings`, `cargo test --release`
      and `python -m pytest python/tests` pass.
- [ ] Size or speed claims come with the command, the data and the before/after numbers.
