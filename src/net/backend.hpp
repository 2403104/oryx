// What every network backend (DPDK, Linux sockets, simulation) must provide.

#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>

namespace oryx::net {

  /// @brief How a packet travels.
  enum class Line : std::uint8_t {
    A, // multicast group A
    B, // multicast group B
    Direct, // sent to one machine only: NAK, STATUS, or a resend
  };

  /// @brief The Ethernet address of a network card: 6 bytes.
  using Mac = std::array<std::uint8_t, 6>;

  /// @brief The address of a machine. Keep a copy to reply to it later.
  struct Peer {
    Mac mac{};
    std::uint16_t port = 0; // UDP port
    std::uint32_t ip = 0; // as a normal number: 10.0.0.2 is 0x0A000002
  };

  /// @brief One received packet.
  struct Packet {
    std::span<const std::byte> bytes {}; // Oryx header + message, valid only inside the handler
    Line line = Line::A; // where it arrived
    Peer from{}; // who sent it
  };

  /// @brief Totals since the start. They show where packets were lost.
  struct Counters {
    std::uint64_t received = 0; // valid packets that were for us
    std::uint64_t sent = 0; // packets handed to the card
    std::uint64_t send_failed = 0; // no room in the send queue
    std::uint64_t missed = 0; // lost on this machine because we were too slow
    std::uint64_t longest_gap_ns = 0; // longest time between two polls
  };

  /// @brief The list of functions that every network backend must have. The compiler checks it.
  /// poll() receives packets, send() and reply() queue packets, flush() hands the queued packets
  /// to the card, and counters() returns the totals.
  /// @tparam B The backend to check, like DpdkBackend.
  /// @note None of these functions may wait.
  template <typename B>
  concept Backend = requires(B backend, void (*handler)(const Packet&), std::size_t max, const Peer& peer, std::span<const std::byte> packet) {
    /// @brief Receives packets and calls handler once for each one.
    /// @param handler (void (*)(const Packet&)) The function to call for each packet.
    /// @param max (std::size_t) The most packets to receive in this call.
    /// @return (std::size_t) How many packets were received.
    { backend.poll(handler, max) } -> std::same_as<std::size_t>;

    /// @brief Queues a packet for everyone on line A or B.
    /// @param line (Line) Line::A or Line::B.
    /// @param packet (std::span of const bytes) The Oryx header + the message.
    /// @return (bool) true if the packet was queued, false if there was no room.
    { backend.send(Line::A, packet) } -> std::same_as<bool>;

    /// @brief Queues a packet for one machine.
    /// @param peer (const Peer&) The machine that gets the packet.
    /// @param packet (std::span of const bytes) The Oryx header + the message.
    /// @return (bool) true if the packet was queued, false if there was no room.
    { backend.reply(peer, packet) } -> std::same_as<bool>;

    /// @brief Hands all queued packets to the network card.
    { backend.flush() } -> std::same_as<void>;

    /// @brief Returns the totals so far.
    /// @return (Counters) Packets received, sent, failed and missed, and the longest time between two polls.
    { backend.counters() } -> std::same_as<Counters>;
  };

} // namespace oryx::net
