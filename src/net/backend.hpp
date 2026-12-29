// What every network backend (DPDK, Linux sockets, simulation) must provide.

#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>

namespace oryx::net {

  // How a packet travels.
  enum class Line : std::uint8_t {
    A, // multicast group A
    B, // multicast group B
    Direct, // sent to one machine only: NAK, STATUS, or a resend
  };

  using Mac = std::array<std::uint8_t, 6>; // Ethernet Address

  // The address of a machine. Keep a copy to reply to it later
  struct Peer {
    Mac mac{};
    std::uint16_t port = 0; // UDP port
    std::uint32_t ip = 0; // as a normal number: 10.0.0.2 is 0x0A000002
  };

  // One received packet.
  struct Packet {
    std::span<const std::byte> bytes {}; // Oryx header + message, valid only inside the handler
    Line line = Line::A; // where it arrived
    Peer from{}; // who sent it
  };

  // Totals since the start. They show where packets were lost.
  struct Counters {
    std::uint64_t received = 0; // valid packets that were for us
    std::uint64_t sent = 0; // packets handed to the card
    std::uint64_t send_failed = 0; // no room in the send queue
    std::uint64_t missed = 0; // lost on this machine because we were too slow
    std::uint64_t longest_gap_ns = 0; // longest time between two polls
  };

  // The compiler checks that a backend has all of these. None of them may wait.
  template <typename B>
  concept Backend = requires(B backend, void (*handler)(const Packet&), std::size_t max, const Peer& peer, std::span<const std::byte> packet) {
    // Receives up to max packets, calls handler for each, returns how many there were.
    { backend.poll(handler, max) } -> std::same_as<std::size_t>;
    // Queues a packet for everyone on line A or B. Returns false if there is no room.
    { backend.send(Line::A, packet) } -> std::same_as<bool>;
    // Queues a packet for one machine. Returns false if there is no room.
    { backend.reply(peer, packet) } -> std::same_as<bool>;
    // Hands all queued packets to the network card.
    { backend.flush() } -> std::same_as<void>;
    // Returns the totals so far.
    { backend.counters() } -> std::same_as<Counters>;
  };

} // namespace oryx::net
