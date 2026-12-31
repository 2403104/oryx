// Kernel bypass: talks to the network card directly through DPDK.
// Polls the card's receive queue, so there are no interrupts and no system calls.

#pragma once

#include "backend.hpp"

#include <atomic>
#include <string>

struct rte_mbuf; // a DPDK packet buffer
struct rte_mempool; // a pool of them

namespace oryx::net {

  /// @brief The settings needed to start the backend.
  struct DpdkConfig {
    std::string device; // PCI address of the card, like "0000:04:00.0"
    std::string ip; // our own ip, like "10.0.0.2"
    std::string group_a = "239.1.1.1"; // multicast group of line A
    std::string group_b = "239.1.2.1"; // multicast group of line B
    std::uint16_t port = 14310; // port of both groups
    std::uint16_t control_port = 14311; // for NAK, STATUS and resends
    bool subscribe = false; // true: receive lines A and B
    int core = 2; // CPU core for the network thread
    bool hugepages = true; // big memory pages, false only for tests
  };

  /// @brief Sends and receives packets directly through the network card with DPDK, without Linux.
  /// @note Create only one per process. The thread that creates it is pinned to config.core.
  /// @warning Only that thread may use it. The one exception is counters().
  class DpdkBackend {
  public:
    /// @brief Starts DPDK, takes the card, and prepares its queues and packet buffers.
    /// @param config (const DpdkConfig&) The settings: the card, our IP, the groups, the ports and the CPU core.
    /// @exception std::invalid_argument An IP address or a group in config is wrong.
    /// @exception std::runtime_error DPDK or the card could not be started.
    explicit DpdkBackend(const DpdkConfig& config);

    /// @brief Sends what is still queued, leaves the groups, then stops the card and DPDK.
    ~DpdkBackend();

    /// @brief Not allowed: a copy makes no sense, because there is only one card.
    DpdkBackend(const DpdkBackend&) = delete;

    /// @brief Not allowed, for the same reason as copying.
    DpdkBackend& operator=(const DpdkBackend&) = delete;

    /// @brief Takes new packets from the card and calls handler once for each one that is for us. Never waits.
    /// @tparam Handler The type of handler: any function or lambda that takes a Packet.
    /// @param handler (Handler&&) Your function. It is called as handler(packet) and must not throw.
    /// @param max (std::size_t) The most packets to take in this call. More than kBurst (64) counts as 64.
    /// @return (std::size_t) How many packets were for us. 0 means there was nothing for us.
    /// @note packet.bytes is valid only inside handler. Copy the bytes if you need them later.
    template <typename Handler>
    std::size_t poll(Handler&& handler, std::size_t max) {
      const std::size_t count = receive(max);
      for(std::size_t i = 0; i < count; i++) {
        handler(packets_[i]);
      }
      release();
      return count;
    }

    /// @brief Queues a packet for everyone who joined line A or B. It is sent at the next flush(),
    /// or earlier if kBurst (64) packets are already waiting.
    /// @param line (Line) Line::A or Line::B. For Line::Direct, use reply() instead.
    /// @param packet (std::span of const bytes) The Oryx header + the message, at most 1472 bytes. The bytes are copied.
    /// @return (bool) true if the packet was queued, false if there was no room.
    /// @exception std::invalid_argument The packet is bigger than 1472 bytes.
    bool send(Line line, std::span<const std::byte> packet);

    /// @brief Queues a packet for one machine only: a NAK, a STATUS or a resend. It is sent at the next
    /// flush(), or earlier if kBurst (64) packets are already waiting.
    /// @param peer (const Peer&) The machine that gets it, usually packet.from of a received packet.
    /// @param packet (std::span of const bytes) The Oryx header + the message, at most 1472 bytes. The bytes are copied.
    /// @return (bool) true if the packet was queued, false if there was no room.
    /// @exception std::invalid_argument The packet is bigger than 1472 bytes.
    bool reply(const Peer& peer, std::span<const std::byte> packet);

    /// @brief Hands the queued packets to the card. If the card is full, the rest waits for the next flush().
    void flush();

    /// @brief Returns the totals since the start, to see where packets were lost.
    /// @return (Counters) Packets received, sent, failed and missed, and the longest time between two polls.
    /// @note Call it from one other thread, a few times per second. It can take 200 microseconds.
    Counters counters();

  private:
    static constexpr std::size_t kBurst = 64; // most packets handled in one go

    /// @brief First half of poll(): takes packets from the card and puts the ones for us in packets_.
    /// It also answers ARP questions and calls keep_membership().
    /// @param max (std::size_t) The most packets to take. More than kBurst (64) counts as 64.
    /// @return (std::size_t) How many packets are in packets_ now.
    std::size_t receive(std::size_t max);

    /// @brief Second half of poll(): gives the buffers in rx_ back, so the card can fill them again.
    void release();

    /// @brief Takes an empty buffer, lets write fill it with a frame, and adds it to tx_.
    /// send(), reply(), ARP and IGMP all use it.
    /// @tparam Write The type of write: any function or lambda that takes a std::byte* and returns a size.
    /// @param write (Write&&) Writes one frame into the buffer and returns its size in bytes.
    /// @return (bool) true if the frame was queued, false if there was no room.
    template <typename Write>
    bool queue(Write&& write);

    /// @brief Once per second: checks the cable and joins the groups when needed. It joins twice after the
    /// cable is connected, and then once per minute, so that switches do not forget us.
    /// @param now (std::uint64_t) The current time in CPU ticks.
    void keep_membership(std::uint64_t now);

    std::uint16_t port_id_ = 0; // DPDK's number for our card
    rte_mempool* pool_ = nullptr; // where empty packet buffers come from
    Peer us_; // our own address
    Peer group_a_; // where line A packets go
    Peer group_b_; // where line B packets go
    bool subscribe_; // copied from the config

    std::array<rte_mbuf*, kBurst> rx_{}; // buffers taken from the card
    std::array<Packet, kBurst> packets_{}; // the packets in them that are for us
    std::size_t rx_count_ = 0; // buffers in rx_
    std::array<rte_mbuf*, kBurst> tx_{}; // buffers waiting for flush()
    std::size_t tx_count_ = 0; // buffers in tx_

    // Times are in CPU ticks, because reading them is very fast.
    std::uint64_t ticks_per_second_ = 0; // speed of the CPU clock that we read
    std::uint64_t last_poll_ = 0; // when we polled last
    std::uint64_t next_check_ = 0; // when keep_membership() has to work again
    unsigned seconds_up_ = 0; // how long the cable has been connected

    // Written by the network thread, read by counters().
    std::atomic<std::uint64_t> received_{0}; // packets that were for us
    std::atomic<std::uint64_t> sent_{0}; // packets handed to the card
    std::atomic<std::uint64_t> send_failed_{0}; // packets with no room in the queue
    std::atomic<std::uint64_t> longest_gap_{0}; // longest time between two polls, in ticks

    // Used only by counters().
    std::uint64_t missed_ = 0; // packets the card lost, in total
    std::uint64_t last_missed_ = 0; // the card's own counter at the last call
    std::uint64_t missed_mask_ = ~std::uint64_t{0}; // for cards whose counter is small and restarts at 0
  };

  // The compiler checks that nothing from the Backend list is missing.
  static_assert(Backend<DpdkBackend>);

} // namespace oryx::net
