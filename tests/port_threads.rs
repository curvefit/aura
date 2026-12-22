//! `PortOptions::threads` and `RevertOptions::threads` hold the core to that many threads. The core keeps its pool, so
//! the threads of the process tell what was used; that takes a process, and so a test file, of its own.
#![cfg(target_os = "linux")]

use aura::{port_bytes, revert_bytes, PortOptions, RevertOptions};

fn threads() -> usize {
    std::fs::read_dir("/proc/self/task").unwrap().count()
}

#[test]
fn threads_are_held_to_the_number_asked_for() {
    let mut csv = String::from("ts,x\n");
    for i in 0..300_000 {
        csv.push_str(&format!("{},{}\n", 1_700_000_000_000i64 + i, i % 977));
    }
    let trip = |threads| {
        let port = PortOptions {
            threads,
            ..Default::default()
        };
        let revert = RevertOptions {
            threads,
            ..Default::default()
        };
        let aura = port_bytes(csv.as_bytes(), Some("t.csv"), &port).unwrap().0;
        assert!(revert_bytes(&aura, &revert).unwrap().0 == csv.as_bytes());
        aura
    };
    let before = threads();
    let one = trip(1);
    assert_eq!(threads(), before);
    let three = trip(3);
    assert_eq!(threads(), before + 2);
    assert!(one == three);
}
