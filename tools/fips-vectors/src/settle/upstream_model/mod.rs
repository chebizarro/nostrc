//! The pinned upstream reference model, vendored because upstream compiles it
//! for fips-core's own tests alone. `history.rs` and `judge.rs` are generated
//! by `libfips-core/tests/tools/adapt_settle_upstream.py` and checked there.
pub mod history;
pub mod judge;
