// Wire format: the fixed 32-byte header, message types, and encode/decode.

#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>

namespace oryx {

  inline constexpr std::uint16_t kMagic = 0x584F;  // shows up as "OX" in a packet capture
  inline constexpr std::uint8_t kVersion = 1;
  inline constexpr std::uint16_t kFlagResend = 1;

  enum class MsgType : std::uint8_t {
    data = 0, 
    nak = 1, 
    status = 2,     // status is how a subscriber tells the publisher "I have read up to here"
    heartbeat = 3,  // A heartbeat is a small packet the publisher sends when it has nothing new to send.
  };

  struct Header {
    // what is it?
    std::uint16_t magic = kMagic;
    std::uint8_t version = kVersion;
    MsgType type = MsgType::data;
    std::uint16_t flags = 0;
    std::uint16_t payload_len = 0;  // how many bytes of message come after the header

    // whose is it?
    std::uint32_t session_id = 0;   // session_id matters when the publisher crashes and restarts, because its sequence numbers start again from 1. It is a random number picked at startup.
    std::uint32_t stream_id = 0;    // stream_id: which channel of messages this is. One publisher can send several, for example stream 42 for prices and stream 43 for news. Each has its own sequence numbers, and a subscriber ignores streams it didn't ask for.

    // Which one?
    std::uint64_t sequence = 0;  // packet number: 1, 2, 3, ...

    // When?
    std::uint64_t sent_ns = 0;  // time it was first sent; a resend keeps the old time
  };

  static_assert(sizeof(Header) == 32, "Header must be 32 bytes long.");
  static_assert(std::has_unique_object_representations_v<Header>); // No hidden gaps
  static_assert(std::endian::native == std::endian::little); 

  // Biggest message that fits in one normal 1500-byte network packet,
  // after the IP (20), UDP (8) and Oryx (32) headers.
  inline constexpr std::size_t kMaxPayload = 1500 - 20 - 8 - sizeof(Header);

  // Puts the header at the front of a packet. The packet must have room for it.
  inline void encode(const Header& header, std::span<std::byte> packet) noexcept { // promises that this function never throws an error
    std::memcpy(packet.data(), &header, sizeof(Header)); 
  }

  // Reads the header from a received packet. Returns false if the packet is bad.
  inline bool decode(std::span<const std::byte> packet, Header& out) noexcept {
    if(packet.size() < sizeof(Header)) return false;
    std::memcpy(&out, packet.data(), sizeof(Header));
    return out.magic == kMagic && out.version == kVersion && out.payload_len == (packet.size() - sizeof(Header));
  }
}  // namespace oryx

/*
A std::span is a view of some memory: it holds a pointer to where the memory starts and how many items are in it. It doesn't own or copy the data.
*/