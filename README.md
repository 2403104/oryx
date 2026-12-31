# Oryx

Reliable messaging over UDP multicast in C++20, for Linux x86-64. One publisher, many subscribers: nothing lost, duplicated or out of order, even when the network drops packets.

Status: project skeleton. Each file only describes its purpose; nothing is implemented yet. The full specification and milestones are in [plan.md](plan.md).

## Top level

- `plan.md`: project specification and build plan
- `CMakeLists.txt`: top-level build file
- `README.md`: this file

## docs/

Project documentation.

- `design.md`: how the system works and why
- `protocol.md`: wire format reference
- `results.md`: benchmark graphs and analysis

## include/oryx/

Public API, the only headers an application includes.

- `oryx.hpp`: entry point; attaches to the media driver and creates publishers and subscribers
- `publisher.hpp`: claim space in the ring and publish messages
- `subscriber.hpp`: poll for in-order messages, plus gap and loss callbacks

## src/

Implementation.

### src/transport/

The reliability protocol.

- `header.hpp`: 32-byte wire header, message types, encode and decode
- `sender.hpp`: publisher side; numbers the messages, sends them on lines A and B, and sends heartbeats
- `receiver.hpp`: subscriber side; takes the packets of both lines and finds the missing numbers
- `term_buffer.cpp`: publisher's copy of sent messages, kept for retransmission
- `arbitrator.cpp`: merges lines A and B, removing duplicates and restoring order
- `gap_tracker.cpp`: tracks missing sequence ranges as intervals
- `nak.cpp`: requests missing messages, with backoff, retries and storm suppression
- `flow_control.cpp`: tracks subscriber positions and handles slow subscribers
- `timing_wheel.cpp`: O(1) timers for NAK re-checks

### src/ipc/

Shared memory between the application and the driver.

- `shm_ring.cpp`: ring buffer mapped twice so wrapped messages stay contiguous
- `hugepage_pool.cpp`: allocates all buffers at startup from 2 MB pages

### src/net/

Network I/O. All backends have the same interface, so the rest of the code works with any of them.

- `backend.hpp`: what every backend must provide: poll, send, reply, flush and counters
- `dpdk_backend.hpp`, `dpdk_backend.cpp`: main backend, polls the network card directly through DPDK (kernel bypass)
- `frame.hpp`: builds and reads the Ethernet, ARP, IPv4, UDP and IGMP headers that Linux normally handles
- `socket_backend.cpp`: second backend, normal Linux sockets, for comparison and for the second computer

DPDK itself is not in this project. It is built separately and installed in `~/dpdk`, as described in section 14.2 of [plan.md](plan.md).

### src/driver/

- `main.cpp`: the driver process, which owns the network card, the protocol and the network thread

## test/

- `support/`: helpers for the tests: a simulated network and a fault injector
- `unit/`: tests for each component on its own
- `property/`: randomised drop and reorder tests that check the output is complete and in order
- `integration/`: the DPDK backend, end to end over virtual cables, with injected faults

## bench/

Benchmarks and the network setup they run on.

- `netns_setup.sh`: creates the network namespaces and the virtual cables between them
- `loss_sweep.sh`: runs the end-to-end test at 0.1% to 5% loss
- `throughput.cpp`: messages per second versus plain multicast
- `latency_hist.cpp`: latency percentiles
- `compare_zmq.cpp`: the same workload over ZeroMQ PGM

## tools/

- `nic.sh`: takes the network card from Linux for DPDK, gives it back, or shows who has it
- `oryx-driver.service`: systemd service that runs the driver and gives the card back when it stops, even after a crash
- `oryxstat.cpp`: prints the driver's live counters
