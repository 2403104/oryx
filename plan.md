# Oryx

Reliable multicast transport in C++20 with kernel bypass. Project specification and build plan, version 0.2.

The name refers to the oryx, an antelope whose two straight horns line up as one when seen from the side: two lines, one stream.

## 0. Summary

Oryx is a reliable messaging transport over UDP multicast. One publisher sends to many subscribers, and every message arrives once and in order, even when the network drops packets.

The network card is driven directly from user space with DPDK. The driver process polls the card's receive queue, so receiving a packet needs no interrupt, no system call and no pass through the Linux network stack.

## 1. Goals

Build a transport library and a driver process that provide:

- one-to-many delivery over UDP multicast
- kernel bypass: the driver process owns the network card and polls its queues directly
- loss detection through sequence numbers
- loss recovery through NAK (negative acknowledgement) and retransmission
- A/B line arbitration: two independent copies of the feed merged into one gapless, duplicate-free, ordered stream
- flow control, so that a slow subscriber cannot corrupt or stall the system
- no system calls on the application's hot path (shared memory between application and driver)

Prove it with measurements:

- correct output under 0.1% to 5% injected packet loss
- recovery latency distribution (p50, p99, p99.9)
- receive latency with DPDK compared with Linux sockets on the same card
- throughput and latency compared with plain multicast and ZeroMQ PGM
- performance counters showing no cache-line contention between cores

## 2. Non-goals

- No disk. Nothing is persisted.
- No trading logic and no order book. The payload is opaque bytes.
- No TCP. Only UDP multicast and a UDP unicast control channel.
- No general-purpose network stack. Oryx implements only the parts of Ethernet, ARP, IPv4, UDP and IGMP that it needs.
- No custom card driver. Oryx uses the driver that DPDK provides.
- No encryption or authentication.
- No portability. Linux on x86-64 and IPv4 only.
- No service discovery. Endpoints are configured.
- No attempt to outperform Aeron. The aim is to understand how such systems work.

## 3. Motivation

- It is a real distributed-systems protocol, with correctness properties that can be violated and failure modes that must be designed for.
- It covers networking, operating system internals, algorithms and low-level performance work in one project.
- Market-data and internal messaging teams run this kind of system, including kernel bypass, A/B feeds, NAK recovery and snapshot recovery.
- The result is easy to demonstrate. A graph of recovery latency under injected loss can be understood in seconds.
- Production alternatives exist (Aeron, Ultra Messaging, TIBCO RV, PGM, NORM). Oryx is a learning and portfolio project, not a product.

## 4. Background

### 4.1 Why multicast

With TCP, one publisher and 50 subscribers means the sender does the work 50 times, and the last receiver gets the data later than the first. With multicast, the sender sends one packet to a group address and the switch copies it to every port that joined.

### 4.2 What multicast costs

UDP has no connection, no retransmission, no ordering guarantee and no acknowledgement. A dropped packet is gone, and nobody is told.

### 4.3 Where packets are lost

- a switch buffer overflows during a short burst
- the card's receive queue overflows because the driver did not poll it in time
- with Linux sockets only: the socket receive buffer overflows

Typical loss is 0.001% to 1%, and it comes in bursts. At 1 million packets per second, 0.01% loss is 100 lost packets every second.

### 4.4 Why a single loss matters

If the payload is incremental state, such as a sequence of updates to a replicated cache, one missing message means every later message is applied to the wrong state. There is no error, only a wrong answer.

### 4.5 What the kernel path costs

With Linux sockets, each packet goes through these steps before the program sees it:

1. The card writes the packet into its receive queue in RAM and raises an interrupt.
2. Linux handles the interrupt, parses the headers, finds the matching socket and adds the packet to the socket buffer.
3. The program makes a system call, and Linux copies the packet into the program's memory.

Under load Linux handles several packets per interrupt, but the cost and its variation remain. Kernel bypass removes steps 2 and 3. The size of the gain on the project's hardware is measured in M8, not assumed.

## 5. Architecture

Each machine runs one driver process and one or more applications. The driver owns the network card. Applications talk only to the driver, through shared memory.

### Publisher side

1. The publisher application writes messages into shared memory without a system call.
2. The driver's network thread:
   - assigns sequence numbers
   - stores each packet in the term buffer for retransmission
   - sends each packet to multicast group A and multicast group B
   - receives NAK and STATUS packets on the control address
   - retransmits from the term buffer on request
   - sends heartbeats when the stream is idle
   - enforces flow control against the slowest subscriber
3. The card transmits the packets.

### Subscriber side

1. The card writes each arriving packet into its receive queue in RAM.
2. The driver's network thread polls that queue and, for each packet:
   - checks the Ethernet, IPv4 and UDP headers and decodes the Oryx header
   - runs arbitration: removes duplicates and restores order across lines A and B
   - detects gaps in the merged stream and schedules NAKs
   - reports its position to the publisher at regular intervals
   - writes the clean, ordered stream into shared memory
3. The subscriber application polls the shared memory and reads the messages without a system call.

### Key decisions

- D1. The driver is a separate process, not a library inside the application.
  - Only one process can own the card, and every application on the machine needs the feed.
  - The feed is received once, however many applications use it.
  - An application crash loses neither the card nor the recovered stream.
- D2. The boundary between application and driver is a shared-memory ring, not a socket.
- D3. Arbitration runs before gap detection. The gap detector sees only the merged stream, so it never reacts to a hole that the other line already filled.
- D4. One network thread owns the card's queues and all protocol state: arbitration, gaps, timers and term buffer.
  - The target card has one receive queue and one send queue, and DPDK does not allow two threads to use the same queue at the same time.
  - At 1 Gbit/s one core is enough. With 64-byte messages the link carries at most about 770,000 packets per second, which leaves about 1.3 microseconds per packet.
  - No locks or queues between threads are needed on the hot path.
- D5. Kernel bypass with DPDK is used from the first milestone. Section 8.1 compares the alternatives.
- D6. Protocol code never calls DPDK directly. It uses the backend interface in section 8.5, so the same code runs on the real card, on Linux sockets and in simulation.

## 6. Wire protocol

Every packet starts with a fixed 32-byte header in little-endian byte order. All fields are naturally aligned and there is no padding. The definition is in src/transport/header.hpp.

| Offset | Size | Field | Meaning |
| --- | --- | --- | --- |
| 0 | 2 | magic | 0x584F, the letters "OX" in a packet capture |
| 2 | 1 | version | protocol version, starts at 1 |
| 3 | 1 | type | message type, see below |
| 4 | 2 | flags | bit 0: retransmission; all other bits are 0 |
| 6 | 2 | payload_len | bytes after the header |
| 8 | 4 | session_id | random number chosen when the publisher starts |
| 12 | 4 | stream_id | logical channel |
| 16 | 8 | sequence | packet number, see below |
| 24 | 8 | sent_ns | time of the first send in nanoseconds; a retransmission keeps the original value |

The largest payload is 1440 bytes: a 1500-byte network packet minus the IPv4 (20), UDP (8) and Oryx (32) headers.

### Sequence numbers

Sequence numbers count packets. They start at 1 in every session and increase by 1 for each DATA packet in a stream. A packet carries one message, so for now they also count messages.

One rule covers every packet from the publisher: a packet with sequence N means that everything before N has already been sent. A subscriber that expects a number lower than N therefore knows exactly what is missing.

### Message types

| Value | Type | Direction | Meaning of the sequence field |
| --- | --- | --- | --- |
| 0 | DATA | publisher to subscribers, multicast on A and B | the number of this packet |
| 1 | NAK | subscriber to publisher, unicast | the first missing number |
| 2 | STATUS | subscriber to publisher, unicast | the next number the subscriber needs |
| 3 | HEARTBEAT | publisher to subscribers, multicast on A and B | the next number the publisher will send |
| 4 | SNAPSHOT | reserved for the stretch goal | not defined yet |

NAK payload:

- last_missing, 8 bytes: the last missing number, inclusive
- subscriber_id, 4 bytes
- reserved, 4 bytes

STATUS payload:

- receiver_window, 4 bytes: how many more packets the subscriber can accept
- subscriber_id, 4 bytes

### Notes

- Heartbeats reveal the loss of the last packet before an idle period. Without them nothing newer would arrive to show the gap.
- A changed session_id tells the subscriber that the publisher restarted, so it resets instead of treating the new numbers as a massive loss.
- No setup message is needed. A heartbeat contains everything a new subscriber has to know.
- The copies on lines A and B contain identical Oryx bytes. The receiver knows the line from the destination group.
- The publisher sends from a fixed control port and receives NAK and STATUS there. A subscriber replies to the source address of the packets it receives, so no further address has to be configured.

## 7. Components

### 7.1 Term buffer (publisher side)

A sent packet is gone. The term buffer keeps the copy that a retransmission needs.

- Memory is divided into 3 terms of 16 MB. One is being written and the other two are kept for retransmission. When the current term is full, the writer moves to the oldest one and overwrites it.
- Packets are stored complete, with their Oryx header, in sequence order.
- A separate index has 65,536 entries. Entry (sequence & 65535) holds the sequence number, the position in the term buffer and the length.

The index is needed because packets have different lengths, so a position cannot be calculated from a sequence number.

To answer a NAK, the publisher reads the index entry. The packet is available if the entry holds the requested number and its position is still inside the retained terms. The publisher then sets the retransmission flag and sends the packet. Terms do not have to be cleared before reuse, because lookups go only through the index.

At a full 1 Gbit/s, the two retained terms hold about 280 ms of 1440-byte messages. With 64-byte messages the index is the limit, at about 85 ms. The complete NAK retry sequence in 7.3 takes less than 15 ms.

A request for older data cannot be served. See 7.6 and 7.7.

### 7.2 Sequence numbers and gap detection (subscriber side)

The subscriber tracks next_expected.

- A packet equal to next_expected is delivered, and next_expected advances.
- A packet above next_expected is parked, because there is a gap in front of it.
- A packet below next_expected was already delivered and is dropped.

Gaps are stored as intervals. "Missing 1002 to 1007" is one entry, and one NAK can request the whole range. Intervals merge when they touch and split when they are partly filled.

A gap is treated as real only after the other line has had its chance to fill it and a short grace period has passed.

### 7.3 NAK recovery

With 500 subscribers, positive acknowledgement would flood the publisher with 500 streams of ACKs. With negative acknowledgement, silence means success and only losses create traffic.

1. A gap is detected in the merged stream.
2. The subscriber waits a short random delay.
3. It sends a NAK for the range to the publisher's control address.
4. It schedules a re-check in the timing wheel.
5. If the gap fills, the timer is cancelled.
6. If not, the NAK is sent again. The delay starts at 200 microseconds and doubles each time, up to 5 retries.
7. After the last retry, the range is declared unrecoverable. The application is told through on_unrecoverable, and the stream continues after the range so that it does not stall. See 7.7 for the application's options.

NAK storm suppression:

- The random delay prevents 200 subscribers from requesting the same packet in the same microsecond.
- Optionally, NAKs are multicast so that other subscribers hear the request and stay quiet.
- Optionally, retransmissions are multicast so that one packet repairs every subscriber.

NAK amplification is measured explicitly: the number of NAKs the publisher receives for one dropped packet, with suppression on and off.

### 7.4 Timing wheel

Thousands of open gaps each need a timer. A heap costs O(log n) per insert and causes cache misses on the hot path. A hashed timing wheel avoids both:

- an array of N buckets, where N is a power of two, each holding a list of timers
- a hand that advances one bucket per tick
- scheduling k ticks ahead uses bucket (now + k) & (N - 1), in O(1)
- expiry visits only the current bucket, in O(1)

The range is N times the tick length. With 512 buckets and a tick of 100 microseconds it is about 51 ms, which covers the retry sequence in 7.3. Longer timers would need a second, coarser wheel.

The network thread advances the hand once per loop. The time is passed in as an argument, so tests can use a simulated clock.

### 7.5 A/B line arbitration

The publisher sends every packet twice, to two multicast groups over two physically separate paths. The two copies carry identical Oryx bytes.

The paths fail independently. If each line loses 1% of its packets independently, the combined loss is 0.01%. This holds only if the paths share no hardware. A shared uplink, a shared switch or a shared network card breaks the assumption.

The arbitrator has three jobs:

- remove duplicates: most packets arrive twice, and delivering both would apply an update twice
- restore order: the faster line can deliver packet 6 before the slower line delivers packet 5, so packet 6 is parked
- expose real gaps: if neither line delivered a packet, the NAK path takes over

Data structures:

- seen bitmap: one bit per sequence number in the window. With WINDOW = 65536 it occupies 8 KB.
  - index = sequence & (WINDOW - 1)
  - word = seen[index >> 6], bit = 1 << (index & 63)
- slot array: for each slot in the window, a reference to the parked packet
- parking pool: 16,384 buffers of 2 KB for parked packets
- next_expected: the next number to deliver

Logic for each packet:

```
if sequence <  next_expected            : already delivered, drop
if sequence >= next_expected + WINDOW   : outside the window, drop and count
if the bit is already set               : duplicate, drop
if sequence == next_expected            : deliver, next_expected++
otherwise                               : set the bit, copy the packet into the parking pool

after a delivery, while the bit for next_expected is set:
    deliver the parked packet, clear the bit, next_expected++
```

A packet that arrives in order goes straight from the card's buffer into the shared-memory ring, with one copy. Only packets that arrive early are parked. They are copied out of the card's buffer, because holding card buffers for long would starve the receive queue. If the parking pool is empty, the packet is dropped and later recovered like any other loss.

Bits must be cleared as the window moves. Sequence 70000 uses the same slot as sequence 4464, so a bit that was not cleared makes the arbitrator discard a new packet. That failure looks exactly like packet loss.

The window must be larger than the maximum line skew plus the longest recovery time plus the worst reordering burst. The starting value is 65536, to be checked against the measured skew.

### 7.6 Flow control

The term buffer is finite. If the publisher overwrites data that a slow subscriber has not received, that subscriber's stream is permanently broken.

- Each subscriber regularly reports the next sequence number it needs in a STATUS message.
- The publisher tracks the lowest number over all subscribers.
- The publisher does not send a packet that is a full window or more ahead of that number.

Policy for a subscriber that cannot keep up:

- Block: the publisher waits. No data is lost, but one slow subscriber slows down everyone.
- Kick: the slow subscriber is removed and must recover by other means. The feed keeps running at full speed. Market-data systems work this way.

Oryx makes the policy configurable per stream, with a timeout before a subscriber is kicked. The default is kick. A kick must always be visible: a counter, a log line and a callback in the subscriber application.

### 7.7 Snapshot recovery (stretch goal)

Once data has left the term buffer, a NAK cannot recover it. The subscriber then has three options:

1. Use a snapshot channel. The publisher regularly sends the full current state together with a sequence number. The subscriber discards its state, loads the snapshot and rejoins the live stream from that number. This is the preferred solution.
2. Rejoin and accept the hole. This is valid only if each message replaces the previous one, never for incremental state.
3. Declare itself stale and stop. Without a snapshot channel this is the only safe choice for incremental state.

Reliability therefore has three layers:

- arbitration handles most losses at no extra delay
- NAK handles the rest at the cost of a round trip
- a snapshot handles a subscriber that fell too far behind

## 8. Network layer and kernel bypass

### 8.1 Choice of technique

| Technique | Interrupts | System calls | Assessment |
| --- | --- | --- | --- |
| Linux sockets | yes | one per packet or batch | simple; kept as the baseline and for the second computer |
| Sockets with busy polling | fewer | one per packet or batch | the full kernel network path remains |
| AF_XDP | fewer with busy polling | one per batch | rejected: the Linux driver of the target card has no XDP support, so only a slow fallback mode would work |
| DPDK | none | none | chosen: a DPDK driver for the target card exists |

### 8.2 Target hardware

| Item | Value | Consequence |
| --- | --- | --- |
| Card | Realtek RTL8168h, 1 Gbit/s, PCI address 0000:04:00.0, Linux name eno1 | supported by the DPDK r8169 driver since version 25.07 |
| Queues | 1 receive, 1 send, up to 4096 slots each | one thread owns the card (D4) |
| Multicast filter | all groups or none | Oryx filters groups in software |
| Processor | Core i5-12450H, 4 performance and 4 efficiency cores | the network thread runs on a performance core |
| Internet connection | Wi-Fi (wlo1) | eno1 can be taken without losing the connection |
| Ethernet ports | one | lines A and B share the card, so independent loss is shown only in tests without the real card |

The DPDK version is 25.11.4, a long-term support release. The package in Fedora 44 is version 24.11 and does not support this card.

### 8.3 Taking the card and returning it

DPDK reaches the card through VFIO, the Linux mechanism that gives a user process safe access to a device.

1. Start: a script disconnects eno1 in NetworkManager, detaches the Linux driver (r8169) and attaches vfio-pci.
2. Run: only the Oryx driver uses the card. Linux no longer sees eno1.
3. Stop: the script attaches the Linux driver again, and eno1 returns.

Rules:

- The card is not returned automatically when the program exits. The Oryx driver therefore runs as a systemd service, and the return step is an ExecStopPost command, which also runs after a crash.
- The binding is not permanent. After a reboot the card belongs to Linux again.
- The script refuses to continue if no other interface provides the default route, so that it cannot cut off the machine's only connection.
- The IOMMU must be on. It limits the card to memory assigned to it, so a bug cannot make the card overwrite other memory. The unsafe VFIO mode without an IOMMU is not used.

### 8.4 What Oryx handles itself

Without the Linux network stack, Oryx has to do the following:

| Layer | Sending | Receiving |
| --- | --- | --- |
| Ethernet | fill in addresses; a multicast group maps to 01:00:5e plus the low 23 bits of the group address | accept IPv4 and ARP, ignore everything else |
| ARP | none | answer requests for the port's own IP address, so that Linux peers can reach it |
| IPv4 | build the header, with TTL 1 and fragmentation disabled | check version, length and destination; reject options and fragments |
| UDP | build the header and checksum | check length, port and checksum |
| IGMP | send an IGMPv3 join at start, repeat it every 60 seconds, and send a leave at stop | none |

- The IGMP join is needed because many switches forward a group only to ports that joined it. Repeating the join keeps the membership alive without handling queries from the switch.
- Oryx does not send ARP requests. Every unicast packet is a reply, and the peer's Ethernet address is known from the packet being answered.
- All peers must be on the same network segment. Routing and VLAN tags are not supported.
- Linux tools such as ping, tcpdump and the firewall do not see this traffic. Oryx's own counters are the main debugging tool.

An Oryx packet on the wire consists of Ethernet (14 bytes), IPv4 (20), UDP (8), the Oryx header (32) and the payload.

### 8.5 Backend interface

The protocol code sees the network only through this interface:

| Operation | Behaviour |
| --- | --- |
| poll(handler, max) | receive up to max packets and call the handler for each, with the packet bytes, the line and the sender |
| send(line, packet) | queue a packet for the group of line A or line B |
| reply(peer, packet) | queue a unicast packet to a sender seen earlier |
| flush() | hand all queued packets to the card |
| counters() | packets received and sent, and packets lost on this machine |

Rules:

- No operation waits. A packet that cannot be sent is counted and treated like a lost packet.
- The packet bytes are valid only inside the handler. Code that needs them longer must copy them. This lets the DPDK backend hand out the card's buffer without a copy.
- Only the network thread calls these functions. The exception is counters(), which only the housekeeping thread calls.
- The backend is a template parameter, so there are no virtual calls on the hot path.

Implementations:

| Backend | Purpose |
| --- | --- |
| DPDK | the real card, and virtual cables in tests |
| Linux sockets | the baseline for comparison, and the second computer, which then needs no DPDK |
| Simulation | many publishers and subscribers in one process, with a simulated clock and repeatable runs |

A fault injector wraps any backend. From a seed it drops, duplicates, delays or reorders packets, and it records exactly what it did.

With Linux sockets, lines A and B may use the same port. A receiving socket must then bind to its group address and turn off IP_MULTICAST_ALL. Otherwise line B also receives the packets of line A.

### 8.6 Buffers and memory

- Packet buffers come from one DPDK pool per port, allocated at startup: 8191 buffers, about 20 MB.
- The receive queue has 4096 slots and the send queue 1024.
- All large memory areas use 2 MB hugepages. 256 pages (512 MB) are reserved, which covers DPDK, the term buffer, the parking pool and the shared-memory rings.
- In the first version every sent packet is copied into a DPDK buffer. Sending directly from the term buffer is an optimisation for M7.

### 8.7 Counting losses

It must always be possible to tell whether the network lost a packet or this machine did. The DPDK backend uses:

- imissed: packets the card dropped because the receive queue was full. On this card the counter has 16 bits, so it is read often and the differences are added up.
- rx_nombuf: failures to allocate a packet buffer
- longest poll gap: the longest time between two polls. At 1 Gbit/s, 4096 slots take at least 2.7 ms to fill, so a shorter gap means the receive queue cannot have overflowed.

Reading the card's counters can take up to 200 microseconds, so only the housekeeping thread does it.

### 8.8 Testing without the card

DPDK can use a normal Linux interface through its af_packet driver. Together with network namespaces and virtual cables (veth), this runs the complete DPDK backend on one machine without the card, without hugepages and without root. It tests correctness, not speed.

On a virtual cable, Linux leaves the UDP checksum of its own packets unfinished. Checksum offload must be turned off on the Linux side (ethtool -K <interface> tx off), otherwise every packet appears damaged.

### 8.9 Verification status

Checked on the target laptop with a prototype on 2026-12-28:

- DPDK 25.11.4 builds with the packages already installed.
- The DPDK driver source recognises this chip version (XID 541) and gives it one receive and one send queue.
- DPDK and Linux sockets exchanged 20,000 packets in each direction over a virtual cable without loss, using the headers described in 8.4.
- With 78 known packets dropped on the way, the receiver reported exactly those 78.
- A NAK sent to an address learned from received packets reached the publisher, and the unicast retransmission came back.
- IGMP join and leave worked through a virtual switch that filters groups.

Not checked yet, because it needs root access and a reboot: DPDK on the real card. This is milestone M0.

## 9. Shared memory between application and driver

The driver creates each ring with memfd_create, on 2 MB hugepages. A memfd has no path, so the application connects to the driver's Unix socket once at startup and receives the file descriptor there.

### Mirrored ring

The data region is mapped twice, back to back, so that the same memory appears at two adjacent addresses:

```
mmap(base,        size, ...)
mmap(base + size, size, ...)   same memfd, same offset
```

A message that crosses the end of the ring is then contiguous in virtual memory, and one memcpy is always enough.

### Layout

- metadata page: version, sizes, session_id, driver process ID and the two liveness counters
- producer page: producer position
- consumer page: consumer position
- data region: the ring itself, mapped twice

### Padding

The producer and consumer positions must not share a cache line, or the two cores compete for it on every update. Shared fields are at least 128 bytes apart, because Intel processors fetch cache lines in pairs. This is verified with perf c2c.

### Liveness

Each side increments its own counter in the metadata page. If an application's counter stops for a configured time, the driver removes its subscription. If the driver's counter stops, the application reports the transport as down. Without this, a crashed subscriber would block flow control forever.

## 10. Threads and cores

| Thread | Work | Core |
| --- | --- | --- |
| network | polls the card, runs the protocol, writes to shared memory | a dedicated performance core, always at 100% |
| housekeeping | counters, logging, application connections, liveness checks | any other core |

The network thread runs this loop:

```
while running:
    backend.poll(on_packet, 64)     receive, arbitrate, write to the ring
    timers.advance(now)             NAK retries, heartbeats, STATUS, IGMP refresh
    take messages from publisher applications, assign numbers, send to A and B
    backend.flush()                 hand queued packets to the card
```

If one core turns out to be too slow, the loop can be split. That decision needs a measurement first.

On the target laptop, processors 0 to 7 are the four performance cores in pairs (0 and 1, 2 and 3, and so on), and 8 to 11 are efficiency cores. The network thread uses processor 2 and the application uses processor 4. Their pair partners 3 and 5 stay idle, because a pair shares one physical core.

Rules:

- The network thread makes no system calls, takes no locks and allocates no memory after startup.
- DPDK pins the calling thread to a core during initialisation, and new threads inherit that. The housekeeping thread must set its own cores.
- For measurements, processors 2 to 5 are isolated with isolcpus, nohz_full and rcu_nocbs, in a separate boot entry so that the laptop can still be used normally.
- All memory is locked with mlockall.

## 11. Public API

```cpp
#include <oryx/oryx.hpp>

// Publisher
oryx::Context ctx{"/run/oryx/driver.sock"};   // connects to the driver once
auto pub = ctx.add_publisher(/*stream_id=*/42);

oryx::Claim claim;
if (pub.try_claim(len, claim)) {              // reserve space in the ring
    std::memcpy(claim.data(), payload, len);
    claim.commit();                           // publish, no system call
} else {
    // back-pressure: flow control is holding the publisher
}

// Subscriber
auto sub = ctx.add_subscriber(/*stream_id=*/42);

sub.poll([](std::uint64_t seq, std::span<const std::byte> msg) {
    handle(seq, msg);                         // always in order
}, /*max_messages=*/64);

// Status callbacks
sub.on_gap_recovered([](auto range, auto latency_ns) { ... });
sub.on_unrecoverable([](auto range) { ... });
sub.on_kicked([] { ... });
sub.on_driver_down([] { ... });
```

- The application writes directly into the ring, so there is no intermediate copy.
- poll() never waits and handles a limited number of messages. The application owns its loop.
- The hot path never throws and never allocates.
- Applications do not link against DPDK.

## 12. Configuration

The driver reads one TOML file at startup.

```toml
[driver]
backend          = "dpdk"                  # dpdk | sockets
socket_path      = "/run/oryx/driver.sock"
network_core     = 2
hugepages        = true

[port.0]
pci              = "0000:04:00.0"
ip               = "10.0.0.2"              # Linux no longer assigns one
rx_slots         = 4096
tx_slots         = 1024

[stream.42]
group_a          = "239.1.1.1:14310"
port_a           = 0
group_b          = "239.1.2.1:14310"
port_b           = 0                       # a second card would be port 1
source           = "10.0.0.1"              # accept only this publisher
control_port     = 14311                   # the publisher sends from and listens on this port
term_length      = 16777216                # 16 MB
window           = 65536
nak_initial_us   = 200
nak_max_retries  = 5
status_period_us = 1000
slow_subscriber  = "kick"                  # kick | block
kick_timeout_ms  = 500
```

## 13. Repository layout

```
oryx/
  CMakeLists.txt
  README.md
  plan.md                  this document
  docs/
    design.md              how the system works and why
    protocol.md            wire format reference
    results.md             benchmark graphs and analysis
  include/oryx/
    oryx.hpp               public API
    publisher.hpp
    subscriber.hpp
  src/
    transport/
      header.hpp           wire header, encode and decode
      sender.hpp           publisher side: numbers, both lines, heartbeats
      receiver.hpp         subscriber side: both lines, missing numbers
      term_buffer.cpp      sent packets and their index
      arbitrator.cpp       duplicate removal and ordering
      gap_tracker.cpp      intervals of missing numbers
      nak.cpp              NAK scheduling and handling
      flow_control.cpp     subscriber positions and slow-subscriber policy
      timing_wheel.cpp
    ipc/
      shm_ring.cpp         mirrored memfd ring
      hugepage_pool.cpp
    net/
      backend.hpp          the backend interface
      dpdk_backend.cpp     kernel bypass
      frame.hpp            Ethernet, ARP, IPv4, UDP and IGMP
      socket_backend.cpp   Linux sockets
    driver/
      main.cpp             the driver process
  test/
    support/               simulation backend and fault injector
    unit/                  one component at a time
    property/              randomised correctness tests
    integration/           virtual cables, end to end
  bench/
    netns_setup.sh         namespaces and virtual cables
    loss_sweep.sh          0.1% to 5% loss
    throughput.cpp
    latency_hist.cpp       round-trip latency histograms
    compare_zmq.cpp
  tools/
    nic.sh                 take the card, return it, show its state
    oryx-driver.service    systemd service, returns the card on exit
    oryxstat.cpp           live counters
```

Most .cpp files have a matching .hpp, which is not listed.

## 14. Build and machine setup

### 14.1 Dependencies

- C++20 with GCC 13 or newer, and CMake
- Linux 5.10 or newer
- DPDK 25.11.4, for the driver process only
- For tests and benchmarks: GoogleTest, Google Benchmark, ethtool, nftables, perf, ZeroMQ with PGM (the Fedora package includes PGM), and Aeron as a stretch goal

Build flags are -O3 and -march=native. Tests also run in separate builds with AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer.

### 14.2 Building DPDK

Only the required drivers are built, which takes about one minute.

```
git clone --depth 1 --branch v25.11.4 https://github.com/DPDK/dpdk-stable ~/src/dpdk
meson setup ~/src/dpdk/build ~/src/dpdk --prefix=$HOME/dpdk --buildtype=release \
    -Dplatform=generic -Dtests=false -Denable_docs=false -Denable_apps=test-pmd \
    -Denable_drivers=bus/pci,bus/vdev,mempool/ring,net/r8169,net/af_packet,net/ring,net/null
ninja -C ~/src/dpdk/build
meson install -C ~/src/dpdk/build
```

Oryx finds DPDK through pkg-config and links these drivers directly: net_r8169, net_af_packet, mempool_ring, bus_pci and bus_vdev. The linker needs --disable-new-dtags together with the rpath, so that the drivers find their own libraries. Fully static linking does not work with the packages installed on this machine.

### 14.3 One-time setup

The laptop's firmware already provides the IOMMU, so no BIOS change is needed. Linux has to be told to use it:

```
sudo grubby --update-kernel=ALL --args="intel_iommu=on iommu=pt"
sudo reboot
ls /sys/kernel/iommu_groups        # must not be empty
```

To undo it, use --remove-args instead of --args.

### 14.4 Taking and returning the card

These are the steps that tools/nic.sh will automate:

```
sudo sysctl vm.nr_hugepages=256
sudo modprobe vfio-pci
sudo nmcli device disconnect eno1  # only if eno1 is connected
sudo ~/dpdk/bin/dpdk-devbind.py --bind=vfio-pci 0000:04:00.0

sudo ~/dpdk/bin/dpdk-devbind.py --bind=r8169 0000:04:00.0
```

### 14.5 Second endpoint

The real card needs something to talk to. There are two options:

- A second computer connected by an Ethernet cable, running the socket backend. This is required for all speed measurements.
- The same laptop over Wi-Fi. Connect eno1 to the home router, send from wlo1 with the socket backend and receive on eno1 with DPDK. This is enough to check that things work, provided the router forwards multicast between Wi-Fi and Ethernet. It is not suitable for measurements.

## 15. Milestones

Each milestone can be demonstrated on its own. The next one starts only when the current one has a test that proves it.

### M0 - Card check

No Oryx code. Turn on the IOMMU, build DPDK, take eno1, run DPDK's test program and return the card.

```
sudo ~/dpdk/bin/dpdk-testpmd -l 2,4 -a 0000:04:00.0 -- --forward-mode=rxonly --auto-start --stats-period 1 --total-num-mbufs=16384
```

Done when: the test program reports the link as up and counts multicast packets sent by the second endpoint, and eno1 works in Linux again after the card is returned.

If the card does not work, development continues on virtual cables and a different machine is needed for the real card. See R4.

### M1 - Multicast over DPDK

1. Backend interface and fault injector.
2. Ethernet, IPv4, UDP, ARP and IGMP handling, with unit tests.
3. DPDK backend, first on a virtual cable.
4. Socket backend.
5. A publisher that sends numbered packets and heartbeats, and a subscriber that reports missing numbers. There is no recovery yet.
6. The same programs on the real card.

Done when:

- With 1% injected loss, the subscriber reports exactly the numbers that the fault injector dropped, including a lost final packet.
- DPDK and sockets work together in both directions.
- On the real card, over a direct cable, 100,000 packets per second for 60 seconds arrive without a gap.

### M2 - NAK recovery

Term buffer with index, control channel, NAK and retransmission.

Done when: the output is byte-identical to the input under 1% loss, verified by comparing a hash of the published and delivered streams.

### M3 - Flow control

STATUS messages, publisher limit, slow-subscriber policy and kick notification.

Done when: a deliberately slow subscriber is kicked and told so, and the throughput of the other subscribers does not change.

### M4 - Timing wheel and NAK suppression

Replace simple timers with the wheel. Add random delays and NAK suppression.

Done when: with 50 simulated subscribers and one dropped packet, the publisher receives far fewer than 50 NAKs. The exact amplification factor is reported. The subscribers run in the simulation backend, because 50 polling processes would need 50 cores.

### M5 - A/B arbitration

Second line, duplicate removal, reordering and parking pool.

Done when: with 1% independent loss on each line, the loss before NAK recovery is about 0.01%, measured over 10 million packets. With identical loss on both lines, it is about 1%.

### M6 - Driver process and shared memory

Move the network thread into the driver process. Add the shared-memory rings, the Unix socket, liveness checks and the systemd service.

Done when:

- strace shows no system calls in the application during normal operation, and none in the network thread on the real card.
- An application that is killed and restarted resumes the stream.
- After the driver is killed, eno1 is back in Linux without manual steps.

### M7 - Performance pass

Core isolation, prefetching, batch sizes, branch-free header checks, and sending directly from the term buffer. Each change is measured on its own and kept only if it helps.

Done when: perf c2c shows almost no contention between driver and application, and the p99.9 latency is measurably lower than before.

### M8 - Comparison and results

Compare Oryx on DPDK, Oryx on sockets, plain multicast and ZeroMQ PGM on the same hardware. Publish the graphs in docs/results.md.

### Stretch goals

- S1: snapshot recovery channel
- S2: multicast NAK and multicast retransmission
- S3: a second network card, for lines that are independent in hardware
- S4: several small messages in one packet
- S5: comparison with Aeron

## 16. Test plan

### Unit tests

- header and frames: encode and decode, wrong lengths, damaged checksums, fragments, IP options
- timing wheel: schedule, fire, cancel, wrap-around
- gap tracker: merge, split, partial fill
- arbitrator: duplicates, reordering, old packets, packets outside the window, window wrap, empty parking pool
- term buffer: lookup, term change, overwritten data, index wrap

### Property tests

Generate N packets and a random pattern of loss, duplication and reordering for each line. Feed both lines through the arbitrator and NAK recovery in the simulation backend. The output must be exactly 1 to N, in order, without duplicates. Thousands of seeds are run, and a failing seed can be replayed.

### Integration tests on virtual cables

These run the real DPDK backend in network namespaces.

- loss: 0.1, 0.5, 1, 2 and 5 percent
- reordering, duplication and delay
- different loss on lines A and B
- line B fails during the run and returns
- the publisher restarts and the session_id changes
- a subscriber crashes and restarts
- one subscriber is slow and the others are not affected
- DPDK on one side and Linux sockets on the other
- joining and leaving a group through a virtual switch that filters groups

### Tests on the real card

- link goes down and returns
- the driver is killed and the card returns to Linux
- one hour at a steady rate, with all losses explained by the counters

### Correctness check

The publisher sends a known pattern with a checksum. The subscriber verifies every message and keeps a running hash. At the end both hashes must match.

### Sanitizers

The unit, property and integration tests run with AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer. ThreadSanitizer cannot see races between two processes, so the shared-memory ring also has a test in which both sides run as threads of one process.

## 17. Benchmarks and metrics

### Counters exported by the driver

- port: packets and bytes received and sent, packets missed by the card, buffer allocation failures, longest poll gap, link state
- line: packets received, gaps seen
- arbitration: packets first seen on A and on B, duplicates, old packets, packets outside the window, parked packets
- gaps: opened, filled by the other line, filled by NAK, unrecoverable
- NAK: sent, retried, suppressed, retransmissions received
- flow control: lowest subscriber position, subscribers kicked
- publisher: messages sent, retransmissions, packets that could not be sent

### Graphs

1. injected loss against remaining loss after arbitration, for independent and identical loss
2. receive latency, DPDK against Linux sockets on the same card
3. recovery latency, from gap detected to gap filled
4. throughput of Oryx on DPDK, Oryx on sockets, plain multicast and ZeroMQ PGM
5. NAK amplification against the number of subscribers, with suppression on and off
6. line skew, as the arrival time difference between the two copies
7. cache-line contention before and after padding
8. throughput of the other subscribers before and after a slow subscriber appears

All latency graphs show the distribution with p50, p99 and p99.9, not averages.

### Method

- Two computers do not share a clock, so latency between them is measured as a round trip. The second computer runs the same echo program in every run, and only the laptop's backend changes.
- Time is read from the processor's time-stamp counter, calibrated at startup, and recorded in a preallocated histogram.
- The laptop runs on mains power with a fixed performance profile. Hardware, kernel, DPDK version and settings are recorded with every result.

## 18. Performance checklist

Kernel bypass:

- [ ] card driven by DPDK, receive queue polled, no interrupts
- [ ] receive and send in batches
- [ ] packet buffers and term buffer on 2 MB hugepages
- [ ] one copy from the card's buffer to the shared-memory ring
- [ ] checksums calculated by the card, if that is faster than in software

Operating system:

- [ ] network thread and application pinned to separate performance cores
- [ ] isolcpus, nohz_full and rcu_nocbs on those cores
- [ ] all memory locked, no allocation after startup

Data structures:

- [ ] intervals for gaps
- [ ] hashed timing wheel for NAK delays
- [ ] power-of-two bitmap for duplicates
- [ ] mirrored ring without a split copy

Generated code:

- [ ] fixed-layout header checks with few branches
- [ ] error handling kept out of the hot path
- [ ] 128-byte spacing for fields shared between cores
- [ ] hot path checked in the generated assembly

Verification:

- [ ] perf stat for branch, cache and TLB misses
- [ ] perf c2c for cache-line contention
- [ ] latency histograms instead of averages

## 19. Failure modes and edge cases

Protocol:

- A subscriber joins during the stream. It takes next_expected from the first packet or heartbeat it receives.
- The publisher restarts. The session_id changes and the subscriber resets.
- One line fails completely. The other line carries the stream, and the failure is counted and reported.
- One line slowly gets worse. The output looks healthy because the other line hides it, so each line is monitored separately.
- Both lines lose the same packets, because of a shared uplink or card. Arbitration cannot help and NAK recovers the loss.
- The last packet before an idle period is lost. The next heartbeat reveals it.
- A bit in the window is not cleared. New packets are dropped as duplicates.
- A subscriber crashes while it holds the lowest position. The liveness check removes it, otherwise the publisher would be blocked forever.
- A NAK asks for data that has left the term buffer. It is reported as unrecoverable and not retried.
- An application crashes while handling a batch. That batch is delivered again after it reconnects, so an application that cannot accept repeats must remember the last sequence number it handled.

Kernel bypass:

- The driver crashes. The card stops and is returned to Linux by the systemd service. Applications see the driver as down.
- The network thread is delayed for more than 2.7 ms. The receive queue may overflow, and the poll gap and the missed counter show it.
- The packet buffer pool runs empty. Packets are lost and counted.
- The cable is unplugged. The link state is monitored, and NAK recovers what the term buffer still holds.
- A switch forgets the group membership. The repeated IGMP join restores it.
- The laptop is suspended. The card loses its state, so the driver must be restarted.
- The wrong card is selected. The script checks the PCI address and the default route before it changes anything.

## 20. Risks and open questions

### Risks

- R1. Scope. The non-goals in section 2 exist to limit it. M0 to M3 already form a complete project.
- R2. Concurrency bugs that appear only under load. Keeping all protocol state in one thread removes most of them. The shared-memory ring is covered by stress tests and ThreadSanitizer.
- R3. A laptop gives noisy measurements because of power saving, heat and two kinds of cores. Results are reported as distributions with the exact configuration.
- R4. DPDK support for this card family is recent and has not been tried on this laptop. M0 answers this before any code depends on it. If it fails, virtual cables still cover all correctness work, but speed measurements need another machine with a well-supported card, such as an Intel i210 or i225. A card cannot be added inside this laptop.
- R5. The laptop has one Ethernet port. Independent loss on lines A and B is therefore shown with the fault injector and virtual cables, not on hardware.
- R6. Speed measurements need a second computer.

### Open questions

- Q1. Should retransmissions be unicast or multicast? Unicast is simpler, and multicast repairs every subscriber at once. To be decided in M4 with measurements.
- Q2. Should there be an optional mode that delivers messages out of order, for payloads that allow it?
- Q3. One shared-memory ring for all streams, or one per stream? One per stream is simpler and avoids one stream blocking another.
- Q4. Is one timing wheel enough, or is a second, coarser wheel needed?
- Q5. Should the driver run without root? VFIO allows it with the right file permissions and memory limits. To be decided in M6.

## 21. Glossary

- A/B feed: two identical copies of a stream sent over separate paths
- arbitration: merging lines A and B into one ordered stream without duplicates
- ARP: the protocol that finds the Ethernet address for an IP address
- backend: the part of Oryx that sends and receives packets, for example DPDK or Linux sockets
- DPDK: a library that drives network cards from user space
- driver process: the Oryx process that owns the card and runs the protocol
- gap: a sequence number that neither line has delivered
- hugepage: a 2 MB memory page, which reduces address translation cost
- IGMP: the protocol used to join and leave multicast groups
- IOMMU: hardware that limits which memory a device can access
- kernel bypass: exchanging packets with the card without the Linux network stack
- NAK: a request to resend missing packets
- NAK storm: many subscribers requesting the same packet at once
- polling: checking repeatedly for new data instead of waiting for an interrupt
- receive queue: memory in which the card places arriving packets
- skew: the arrival time difference between the two copies of a packet
- term: a fixed-size part of the publisher's send history
- VFIO: the Linux mechanism that gives a user process access to a device
- window: the range of sequence numbers a receiver can hold at once

## 22. References

- DPDK r8169 driver: doc.dpdk.org/guides/nics/r8169.html
- DPDK Linux drivers and VFIO: doc.dpdk.org/guides/linux_gsg/linux_drivers.html
- DPDK af_packet driver: doc.dpdk.org/guides/nics/af_packet.html
- Aeron: github.com/aeron-io/aeron
- RFC 768: UDP
- RFC 791: IPv4
- RFC 826: ARP
- RFC 1112: multicast addressing on Ethernet
- RFC 3208: PGM, Pragmatic General Multicast
- RFC 3376: IGMP version 3
- RFC 4607: Source-Specific Multicast
- RFC 5740: NORM, NACK-Oriented Reliable Multicast
- Linux timing wheel: kernel/time/timer.c

## 23. Revision history

- 0.2, 2026-12-28: kernel bypass with DPDK from the first milestone. New network layer section, hardware check and machine setup. AF_XDP removed. Wire format matched to header.hpp. Threads reduced to one network thread and one housekeeping thread.
- 0.1, 2026-12-27: first version.
