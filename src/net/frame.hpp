// Builds and reads the network headers that Linux normally handles for us:
// Ethernet, ARP, IPv4, UDP and IGMP.

#pragma once

#include "backend.hpp"

#include <cstring>
#include <optional>

#include <netinet/in.h>
#include <rte_arp.h>
#include <rte_ether.h>
#include <rte_ip.h>
#include <rte_udp.h>

namespace oryx::net {

  // Sizes in bytes.
  inline constexpr std::size_t kEthernet = 14;                    // Ethernet header
  inline constexpr std::size_t kIpv4 = 20;                        // IPv4 header
  inline constexpr std::size_t kUdp = 8;                          // UDP header
  inline constexpr std::size_t kMaxPacket = 1500 - kIpv4 - kUdp;  // Oryx header + message
  inline constexpr std::size_t kMinFrame = 60;                    // Ethernet's minimum size

  // Byte order: networks send the number 0x1234 as 12 34, but our CPU stores it as 34 12.
  // rte_cpu_to_be_* and rte_be_to_cpu_* convert between the two.

  /// @brief Calculates the Ethernet address of a multicast group: 01:00:5e + the low 23 bits of the group.
  /// @param group (std::uint32_t) The group as a normal number: 239.1.1.1 is 0xEF010101.
  /// @return (Mac) The Ethernet address: 239.1.1.1 gives 01:00:5e:01:01:01.
  /// @note 32 groups share one Ethernet address, so the receiver must check the IP address too.
  inline Mac group_mac(std::uint32_t group) {
    return {0x01, 0x00, 0x5e, static_cast<std::uint8_t>((group >> 16) & 0x7f), static_cast<std::uint8_t>(group >> 8), static_cast<std::uint8_t>(group)};
  }

  /// @brief Writes the Ethernet header at the start of a frame.
  /// @param frame (std::byte*) Where to write it. Needs room for kEthernet (14) bytes.
  /// @param to (const Mac&) Ethernet address of the receiver.
  /// @param from (const Mac&) Ethernet address of the sender.
  /// @param type (std::uint16_t) What comes after this header: RTE_ETHER_TYPE_IPV4 or RTE_ETHER_TYPE_ARP.
  inline void write_ethernet(std::byte* frame, const Mac& to, const Mac& from, std::uint16_t type) {
    rte_ether_hdr eth{};
    std::memcpy(&eth.dst_addr, to.data(), to.size());
    std::memcpy(&eth.src_addr, from.data(), from.size());
    eth.ether_type = rte_cpu_to_be_16(type);
    std::memcpy(frame, &eth, sizeof(eth));
  }

  /*
  UDP
  +----------+--------+-------+--------+-----------------+-------+
  | Ethernet |  IPv4  |  UDP  |  Oryx  |     Message     |  FCS  |
  |    14    |   20   |   8   |   32   |    0 to 1440    |   4   |
  +----------+--------+-------+--------+-----------------+-------+
  */

  /// @brief Writes a complete frame: the Ethernet, IPv4 and UDP headers, and then the payload.
  /// It also calculates both checksums.
  /// @param frame (std::byte*) Where to write the frame. Needs room for the payload + 42 bytes.
  /// @param from (const Peer&) The sender, which is us.
  /// @param to (const Peer&) The receiver: a multicast group or one machine.
  /// @param payload (std::span of const bytes) What to send: Oryx + Message, at most kMaxPacket (1472) bytes.
  /// @return (std::size_t) The size of the frame in bytes: the payload + 42.
  /// @note The size does not include the FCS, because the card adds it, not us.
  /// @warning The size of the payload is not checked here. DpdkBackend::reply() checks it.
  inline std::size_t write_udp(std::byte* frame, const Peer& from, const Peer& to, std::span<const std::byte> payload) {
    write_ethernet(frame, to.mac, from.mac, RTE_ETHER_TYPE_IPV4);

    rte_ipv4_hdr ip{};
    ip.version_ihl = 0x45; // IPv4 with a 20-byte header
    ip.total_length = rte_cpu_to_be_16(static_cast<std::uint16_t>(kIpv4 + kUdp + payload.size()));
    ip.fragment_offset = rte_cpu_to_be_16(RTE_IPV4_HDR_DF_FLAG); // never split this packet
    ip.time_to_live = 1; // stay on the local network
    ip.next_proto_id = IPPROTO_UDP;
    ip.src_addr = rte_cpu_to_be_32(from.ip);
    ip.dst_addr = rte_cpu_to_be_32(to.ip);
    ip.hdr_checksum = rte_ipv4_cksum(&ip);
    std::memcpy(frame + kEthernet, &ip, sizeof(ip));

    rte_udp_hdr udp{};
    udp.src_port = rte_cpu_to_be_16(from.port);
    udp.dst_port = rte_cpu_to_be_16(to.port);
    udp.dgram_len = rte_cpu_to_be_16(static_cast<std::uint16_t>(kUdp + payload.size()));
    std::byte* const udp_start = frame + kEthernet + kIpv4;
    std::memcpy(udp_start, &udp, sizeof(udp));
    std::memcpy(udp_start + kUdp, payload.data(), payload.size());
    // The checksum covers the payload too, so it is filled in last.
    udp.dgram_cksum = rte_ipv4_udptcp_cksum(&ip, udp_start);
    std::memcpy(udp_start, &udp, sizeof(udp));

    return kEthernet + kIpv4 + kUdp + payload.size();
  }

  /// @brief A received UDP packet, split into its parts.
  struct UdpFrame {
    Peer from; // who sent it
    std::uint32_t to_ip; // a multicast group or our own IP
    std::uint16_t to_port; // port of the group, or our control port
    std::span<const std::byte> payload; // points into the frame, not a copy
  };

  /// @brief Reads the UDP packet inside a received frame, after checking its sizes and checksums.
  /// @param frame (std::span of const bytes) The whole frame, starting with the Ethernet header.
  /// @return (std::optional of UdpFrame) The packet, or std::nullopt (nothing) if the frame is
  /// something else, only a piece of a bigger packet, or damaged.
  /// @note The payload in the result points into frame, so use it only while frame still exists.
  inline std::optional<UdpFrame> read_udp(std::span<const std::byte> frame) {
    if(frame.size() < kEthernet + kIpv4 + kUdp) return std::nullopt; // too short
    const std::byte* const udp_start = frame.data() + kEthernet + kIpv4;

    rte_ether_hdr eth;
    rte_ipv4_hdr ip;
    rte_udp_hdr udp;

    // Copy the headers out, so that we can read their fields safely.
    std::memcpy(&eth, frame.data(), sizeof(eth));
    std::memcpy(&ip, frame.data() + kEthernet, sizeof(ip));
    std::memcpy(&udp, udp_start, sizeof(udp));

    const std::size_t ip_size = rte_be_to_cpu_16(ip.total_length);
    const std::size_t udp_size = rte_be_to_cpu_16(udp.dgram_len);
    if (eth.ether_type != rte_cpu_to_be_16(RTE_ETHER_TYPE_IPV4) ||
        ip.version_ihl != 0x45 ||                                // we do not support IP options
        ip.next_proto_id != IPPROTO_UDP ||
        (ip.fragment_offset & rte_cpu_to_be_16(0x3FFF)) != 0 ||  // a piece of a bigger packet
        udp_size < kUdp || ip_size != kIpv4 + udp_size ||        // the sizes do not fit together
        ip_size > frame.size() - kEthernet ||                    // the end is missing
        rte_raw_cksum(&ip, sizeof(ip)) != 0xFFFF)                // damaged IPv4 header
      return std::nullopt;
    // A UDP checksum of 0 means the sender did not calculate one.
    if (udp.dgram_cksum != 0 && rte_ipv4_udptcp_cksum_verify(&ip, udp_start) != 0)
      return std::nullopt;

    UdpFrame result{};
    std::memcpy(result.from.mac.data(), &eth.src_addr, result.from.mac.size());
    result.from.port = rte_be_to_cpu_16(udp.src_port);
    result.from.ip = rte_be_to_cpu_32(ip.src_addr);
    result.to_ip = rte_be_to_cpu_32(ip.dst_addr);
    result.to_port = rte_be_to_cpu_16(udp.dst_port);
    result.payload = {udp_start + kUdp, udp_size - kUdp};
    return result;
  }

  /*
  frame:  | Ethernet header (14) | ARP message (28) |
                copy to eth           copy to arp
  */

  /// @brief Answers the ARP question "who has this IP address?" if the question is about ours.
  /// @param frame (std::span of const bytes) The received frame. It can be anything, not only ARP.
  /// @param us (const Peer&) Our own machine. Only ip and mac are used.
  /// @param answer (std::byte*) Where to write the answer. Needs room for kMinFrame (60) bytes.
  /// @return (std::size_t) The size of the answer (60), or 0 if there is nothing to answer.
  /// @note ARP = Address Resolution Protocol. It finds the Ethernet address of an IP address.
  inline std::size_t answer_arp(std::span<const std::byte> frame, const Peer& us, std::byte* answer) {
    rte_ether_hdr eth;
    rte_arp_hdr arp; // address resolution protocol
    if(frame.size() < sizeof(eth) + sizeof(arp)) return 0;
    std::memcpy(&eth, frame.data(), sizeof(eth));
    std::memcpy(&arp, frame.data() + sizeof(eth), sizeof(arp));

    // In the ARP names, s = sender, t = target, ha = Ethernet address, ip = IP address.
    if (eth.ether_type != rte_cpu_to_be_16(RTE_ETHER_TYPE_ARP) ||
        arp.arp_opcode != rte_cpu_to_be_16(RTE_ARP_OP_REQUEST) ||
        arp.arp_data.arp_tip != rte_cpu_to_be_32(us.ip))
      return 0;

    // Turn the question into the answer: the asker becomes the target, we become the sender.
    Mac asker;
    std::memcpy(asker.data(), &arp.arp_data.arp_sha, asker.size());
    arp.arp_opcode = rte_cpu_to_be_16(RTE_ARP_OP_REPLY);
    arp.arp_data.arp_tha = arp.arp_data.arp_sha;
    arp.arp_data.arp_tip = arp.arp_data.arp_sip;
    std::memcpy(&arp.arp_data.arp_sha, us.mac.data(), us.mac.size());
    arp.arp_data.arp_sip = rte_cpu_to_be_32(us.ip);
    // An ARP message is short, so zeros fill the frame up to the minimum size.
    std::memset(answer, 0, kMinFrame);
    write_ethernet(answer, asker, us.mac, RTE_ETHER_TYPE_ARP);
    std::memcpy(answer + sizeof(eth), &arp, sizeof(arp));
    return kMinFrame;
  }

  /// @brief Writes the IGMP message that joins or leaves both groups.
  /// Switches use it to decide which cables get the packets of a group.
  /// @param frame (std::byte*) Where to write the frame. Needs room for 62 bytes.
  /// @param us (const Peer&) Our own machine. Only ip and mac are used.
  /// @param group_a (std::uint32_t) The group of line A as a normal number.
  /// @param group_b (std::uint32_t) The group of line B as a normal number.
  /// @param join (bool) true = join both groups, false = leave both groups.
  /// @return (std::size_t) The size of the frame, which is always 62 bytes.
  /// @note IGMP = Internet Group Management Protocol.
  inline std::size_t write_igmp(std::byte* frame, const Peer& us, std::uint32_t group_a, std::uint32_t group_b, bool join) {
    constexpr std::uint32_t kReportAddress = RTE_IPV4(224, 0, 0, 22); // where IGMPv3 reports are sent
    write_ethernet(frame, group_mac(kReportAddress), us.mac, RTE_ETHER_TYPE_IPV4);
    // The IPv4 header with one option after it.
    struct {
      rte_ipv4_hdr header{};
      std::uint8_t router_alert[4] = {0x94, 0x04, 0, 0};  // an option that IGMP requires
    } ip;

    // One entry for each group.
    struct Group {
      std::uint8_t action;
      std::uint8_t unused = 0;
      std::uint16_t source_count = 0; // we do not list single senders
      std::uint32_t address;
    };
    const std::uint8_t action = join ? 4 : 3; // the IGMPv3 codes for join and leave
    struct {
      std::uint8_t type = 0x22;  // IGMPv3 report
      std::uint8_t unused_1 = 0;
      std::uint16_t checksum = 0;
      std::uint16_t unused_2 = 0;
      std::uint16_t group_count = rte_cpu_to_be_16(2);
      Group groups[2];
    } report {.groups = {{.action = action, .address = rte_cpu_to_be_32(group_a)}, {.action = action, .address = rte_cpu_to_be_32(group_b)}}};

    static_assert(sizeof(ip) == 24 && sizeof(report) == 24, "Size of ip needs to be 24 and size of report needs to be 24.");

    ip.header.version_ihl = 0x46; // IPv4 with a 24-byte header
    ip.header.type_of_service = 0xC0; // network control, required by the IGMP standard
    ip.header.total_length = rte_cpu_to_be_16(sizeof(ip) + sizeof(report));
    ip.header.time_to_live = 1; // stay on the local network
    ip.header.next_proto_id = IPPROTO_IGMP;
    ip.header.src_addr = rte_cpu_to_be_32(us.ip);
    ip.header.dst_addr = rte_cpu_to_be_32(kReportAddress);
    // The checksums cover all the fields, so they are filled in last.
    ip.header.hdr_checksum = static_cast<std::uint16_t>(~rte_raw_cksum(&ip, sizeof(ip)));
    report.checksum = static_cast<std::uint16_t>(~rte_raw_cksum(&report, sizeof(report)));

    std::memcpy(frame + kEthernet, &ip, sizeof(ip));
    std::memcpy(frame + kEthernet + sizeof(ip), &report, sizeof(report));
    return kEthernet + sizeof(ip) + sizeof(report);
  }

} // namespace oryx::net
