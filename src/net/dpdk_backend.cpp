// Kernel bypass: talks to the network card directly through DPDK.

#include "dpdk_backend.hpp"

#include "frame.hpp"

#include <algorithm>
#include <stdexcept>
#include <vector>

#include <arpa/inet.h>
#include <rte_cycles.h>
#include <rte_eal.h>
#include <rte_errno.h>
#include <rte_ethdev.h>
#include <rte_mbuf.h>

namespace oryx::net {

  // Small helpers that only this file can use.
  namespace {
    constexpr unsigned kBuffers = 8191; // packet buffers in the pool, DPDK works best with a power of two minus one
    constexpr unsigned kBufferCache = 256; // free buffers kept ready for our thread, because taking those is faster

    /// @brief Stops with a clear error message if a DPDK function failed.
    /// @param result (int) What the DPDK function returned. Below 0 means that it failed.
    /// @param what (const std::string&) What we tried to do. It becomes part of the message.
    /// @exception std::runtime_error The result is below 0.
    void check(int result, const std::string& what) {
      if (result < 0) throw std::runtime_error("dpdk: " + what + ": " + rte_strerror(-result));
    }

    /// @brief Turns the text of an IPv4 address into a number.
    /// @param text (const std::string&) The address, like "10.0.0.2".
    /// @return (std::uint32_t) The address as a normal number: "10.0.0.2" gives 0x0A000002.
    /// @exception std::invalid_argument The text is not an IPv4 address.
    std::uint32_t parse_ip(const std::string& text) {
      in_addr address{};
      if(::inet_pton(AF_INET, text.c_str(), &address) != 1) {
        throw std::invalid_argument("not an IPv4 address: '" + text + "'");
      }
      return ntohl(address.s_addr); // from network byte order to a normal number
    }

    /// @brief Turns the text of a multicast group into a Peer that we can send to.
    /// @param text (const std::string&) The group, like "239.1.1.1".
    /// @param port (std::uint16_t) The UDP port of the group.
    /// @return (Peer) The IP address and port of the group, and its Ethernet address from group_mac().
    /// @exception std::invalid_argument The text is not a multicast address (224.0.0.0 to 239.255.255.255).
    Peer parse_group(const std::string& text, std::uint16_t port) {
      const std::uint32_t ip = parse_ip(text);
      if(!IN_MULTICAST(ip)) throw std::invalid_argument("not a multicast address: '" + text + "'");
      return {group_mac(ip), port, ip};
    }

    /// @brief Starts DPDK with our settings: which CPU core, which card, and hugepages or not.
    /// @param config (const DpdkConfig&) The settings. It uses core, device and hugepages.
    /// @exception std::runtime_error DPDK could not start, for example because no hugepages are reserved.
    void start_dpdk(const DpdkConfig& config) {
      const bool is_virtual = config.device.starts_with("net_"); // a test device, not a card

      // -l: the CPU core to use. --in-memory: leave no files behind, and give the hugepages back at the end.
      // --no-telemetry: turn off DPDK's own monitoring, which we do not need.
      std::vector<std::string> args = {"oryx", "-l", std::to_string(config.core), "--in-memory", "--no-telemetry"};
      // -a: use only this card. --vdev: make a test device instead.
      args.insert(args.end(), {is_virtual ? "--vdev" : "-a", config.device});
      if(is_virtual) args.push_back("--no-pci"); // never touch a real card in tests
      // Without hugepages, use 256 MB of normal memory.
      if(!config.hugepages) args.insert(args.end(), {"--no-huge", "-m", "256"});

      // DPDK wants the settings in the same form as main() gets them: a list of char*.
      std::vector<char*> argv;
      for (std::string& arg : args) argv.push_back(arg.data());
      if (rte_eal_init(static_cast<int>(argv.size()), argv.data()) < 0) check(-rte_errno, "start");
    }
  } // namespace

  /// @brief Starts DPDK, takes the card, and prepares its queues and packet buffers.
  /// @param config (const DpdkConfig&) The settings: the card, our IP, the groups, the ports and the CPU core.
  /// @exception std::invalid_argument An IP address or a group in config is wrong.
  /// @exception std::runtime_error DPDK or the card could not be started.
  DpdkBackend::DpdkBackend(const DpdkConfig& config)
    : us_{{}, config.control_port, parse_ip(config.ip)},
      group_a_(parse_group(config.group_a, config.port)),
      group_b_(parse_group(config.group_b, config.port)),
      subscribe_(config.subscribe) {
    start_dpdk(config);

    // rte_eth_dev_count_avail() returns how many network ports DPDK can use right now.
    if(rte_eth_dev_count_avail() != 1) {
      throw std::runtime_error("dpdk: cannot use '" + config.device + "'. Is it bound to vfio-pci?");
    }

    port_id_ = static_cast<std::uint16_t>(rte_eth_find_next(0)); // the number DPDK gave our card

    rte_eth_dev_info info{};
    check(rte_eth_dev_info_get(port_id_, &info), "read card information");
    // This card's counter for missed packets has only 16 bits and starts again at 0.
    if(std::string(info.driver_name) == "net_r8169") missed_mask_ = 0xFFFF;

    // One receive queue and one send queue, as long as the card allows.
    const rte_eth_conf conf{};
    std::uint16_t rx_slots = 4096;
    std::uint16_t tx_slots = 1024;
    check(rte_eth_dev_configure(port_id_, 1, 1, &conf), "configure card");
    check(rte_eth_dev_adjust_nb_rx_tx_desc(port_id_, &rx_slots, &tx_slots), "queue sizes");

    // The pool holds the empty packet buffers. The card writes the received packets into them.
    pool_ = rte_pktmbuf_pool_create("oryx", kBuffers, kBufferCache, 0, RTE_MBUF_DEFAULT_BUF_SIZE, SOCKET_ID_ANY);
    if(pool_ == nullptr) check(-rte_errno, "allocate packet buffers");
    const auto memory = static_cast<unsigned>(SOCKET_ID_ANY); // any memory will do
    check(rte_eth_rx_queue_setup(port_id_, 0, rx_slots, memory, nullptr, pool_), "receive queue");
    check(rte_eth_tx_queue_setup(port_id_, 0, tx_slots, memory, nullptr), "send queue");
    check(rte_eth_dev_start(port_id_), "start card");

    // Our own Ethernet address is stored in the card.
    rte_ether_addr mac{};
    check(rte_eth_macaddr_get(port_id_, &mac), "read Ethernet address");
    std::memcpy(us_.mac.data(), &mac, us_.mac.size());

    // Accept every packet and let receive() keep only ours. The driver of our card
    // receives multicast only in this mode.
    if(subscribe_) check(rte_eth_promiscuous_enable(port_id_), "accept multicast");
    ticks_per_second_ = rte_get_tsc_hz(); // needed to turn CPU ticks into seconds
  }

  /// @brief Sends what is still queued, leaves the groups, then stops the card and DPDK.
  DpdkBackend::~DpdkBackend() {
    flush();
    // Tell the switch that we leave both groups.
    if (subscribe_)
        queue([&](std::byte* out) { return write_igmp(out, us_, group_a_.ip, group_b_.ip, false); });
    flush();
    rte_delay_ms(10);  // let the last packets leave the card
    rte_eth_dev_stop(port_id_);
    rte_eth_dev_close(port_id_);
    rte_eal_cleanup();
  }

  /// @brief First half of poll(): takes packets from the card and puts the ones for us in packets_.
  /// It also answers ARP questions and calls keep_membership().
  /// @param max (std::size_t) The most packets to take. More than kBurst (64) counts as 64.
  /// @return (std::size_t) How many packets are in packets_ now.
  std::size_t DpdkBackend::receive(std::size_t max) {
    const std::uint64_t now = rte_rdtsc(); // current time from the CPU's own clock counter
    // Remember the longest time between two polls. If it is long, packets can get lost.
    if(last_poll_ != 0 && (now - last_poll_ > longest_gap_.load(std::memory_order_relaxed))) {
      longest_gap_.store(now - last_poll_, std::memory_order_relaxed);
    }
    last_poll_ = now;
    if(subscribe_) keep_membership(now);

    // This is the poll: look into the card's receive queue and take what is there.
    rx_count_ = rte_eth_rx_burst(port_id_, 0, rx_.data(), static_cast<std::uint16_t>(std::min(max, kBurst)));
    std::size_t count = 0;
    for(std::size_t i = 0; i < rx_count_; i++) {
      const std::span frame{rte_pktmbuf_mtod(rx_[i], const std::byte*), rte_pktmbuf_data_len(rx_[i])};
      if(const auto udp = read_udp(frame)) {
        // The destination address tells us which line it is.
        Line line;
        if (udp->to_ip == us_.ip && udp->to_port == us_.port) line = Line::Direct;
        else if (!subscribe_ || udp->to_port != group_a_.port) continue; // not for us
        else if (udp->to_ip == group_a_.ip) line = Line::A;
        else if (udp->to_ip == group_b_.ip) line = Line::B;
        else continue; // some other group
        packets_[count++] = {udp -> payload, line, udp -> from};
      } else {
        // Not a UDP packet. Maybe it is an ARP question about our IP address.
        std::array<std::byte, kMinFrame> answer;
        if(const std::size_t size = answer_arp(frame, us_, answer.data())) {
          queue([&](std::byte* out) {
            std::memcpy(out, answer.data(), size);
            return size;
          });
        }
      }
    }
    if(count != 0) received_.fetch_add(count, std::memory_order_relaxed);
    return count;
  }

  /// @brief Second half of poll(): gives the buffers in rx_ back, so the card can fill them again.
  void DpdkBackend::release() {
    for (std::size_t i = 0; i < rx_count_; ++i) rte_pktmbuf_free(rx_[i]);
    rx_count_ = 0;
  }

  /// @brief Queues a packet for everyone who joined line A or B. It is sent at the next flush(),
  /// or earlier if kBurst (64) packets are already waiting.
  /// @param line (Line) Line::A or Line::B. For Line::Direct, use reply() instead.
  /// @param packet (std::span of const bytes) The Oryx header + the message, at most 1472 bytes. The bytes are copied.
  /// @return (bool) true if the packet was queued, false if there was no room.
  /// @exception std::invalid_argument The packet is bigger than 1472 bytes.
  bool DpdkBackend::send(Line line, std::span<const std::byte> packet) {
    return reply(line == Line::A ? group_a_ : group_b_, packet);
  }

  /// @brief Queues a packet for one machine only: a NAK, a STATUS or a resend. It is sent at the next
  /// flush(), or earlier if kBurst (64) packets are already waiting.
  /// @param peer (const Peer&) The machine that gets it, usually packet.from of a received packet.
  /// @param packet (std::span of const bytes) The Oryx header + the message, at most 1472 bytes. The bytes are copied.
  /// @return (bool) true if the packet was queued, false if there was no room.
  /// @exception std::invalid_argument The packet is bigger than 1472 bytes.
  bool DpdkBackend::reply(const Peer& peer, std::span<const std::byte> packet) {
    if(packet.size() > kMaxPacket) throw std::invalid_argument("packet is too big");
    return queue([&](std::byte* out) { return write_udp(out, us_, peer, packet); });
  }

  /// @brief Takes an empty buffer, lets write fill it with a frame, and adds it to tx_.
  /// send(), reply(), ARP and IGMP all use it.
  /// @tparam Write The type of write: any function or lambda that takes a std::byte* and returns a size.
  /// @param write (Write&&) Writes one frame into the buffer and returns its size in bytes.
  /// @return (bool) true if the frame was queued, false if there was no room.
  template <typename Write>
  bool DpdkBackend::queue(Write&& write) {
    if(tx_count_ == kBurst) flush(); // the list is full, so try to empty it first
    // nullptr means: the list is still full, or no empty buffer is left.
    rte_mbuf* const buffer = tx_count_ < kBurst ? rte_pktmbuf_alloc(pool_) : nullptr;
    if(buffer == nullptr) {
      send_failed_.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    const std::size_t size = write(rte_pktmbuf_mtod(buffer, std::byte*));
    buffer -> data_len = static_cast<std::uint16_t>(size); // bytes in this buffer
    buffer -> pkt_len = static_cast<std::uint32_t>(size); // bytes in the packet, the same because we use one buffer
    tx_[tx_count_++] = buffer;
    return true;
  }

  /// @brief Hands the queued packets to the card. If the card is full, the rest waits for the next flush().
  void DpdkBackend::flush() {
    if(tx_count_ == 0) return;
    const std::size_t sent = rte_eth_tx_burst(port_id_, 0, tx_.data(), static_cast<std::uint16_t>(tx_count_));
    // If the card is full, the rest moves to the front and waits for the next flush.
    std::copy(tx_.begin() + static_cast<std::ptrdiff_t>(sent), tx_.begin() + static_cast<std::ptrdiff_t>(tx_count_), tx_.begin());
    tx_count_ -= sent;
    sent_.fetch_add(sent, std::memory_order_relaxed);
  }

  /// @brief Once per second: checks the cable and joins the groups when needed. It joins twice after the
  /// cable is connected, and then once per minute, so that switches do not forget us.
  /// @param now (std::uint64_t) The current time in CPU ticks.
  void DpdkBackend::keep_membership(std::uint64_t now) {
    if(now < next_check_) return; // less than a second since the last check
    next_check_ = now + ticks_per_second_;

    rte_eth_link link{};
    if (rte_eth_link_get_nowait(port_id_, &link) != 0 || link.link_status == RTE_ETH_LINK_DOWN) {
      seconds_up_ = 0; // no cable, so start counting again when it is back
      return;
    }
    // Join in the first two seconds, because one message can get lost, and then every minute.
    const bool join_now = seconds_up_ < 2 || seconds_up_ % 60 == 0;
    if(join_now && !queue([&](std::byte* out) {
      return write_igmp(out, us_, group_a_.ip, group_b_.ip, true);
    })) {
      return; // no room, try again in a second
    }
    seconds_up_++;
  }

  /// @brief Returns the totals since the start, to see where packets were lost.
  /// @return (Counters) Packets received, sent, failed and missed, and the longest time between two polls.
  /// @note Call it from one other thread, a few times per second. It can take 200 microseconds.
  Counters DpdkBackend::counters() {
    rte_eth_stats stats{};
    if (rte_eth_stats_get(port_id_, &stats) == 0) {
      const std::uint64_t total = stats.imissed;
      // The mask keeps the difference correct when a small counter started again at 0.
      missed_ += (total - last_missed_) & missed_mask_;
      last_missed_ = total;
    }
    return {
      .received = received_.load(std::memory_order_relaxed),
      .sent = sent_.load(std::memory_order_relaxed),
      .send_failed = send_failed_.load(std::memory_order_relaxed),
      .missed = missed_ + stats.rx_nombuf, // rx_nombuf: no empty buffer was free
      // From CPU ticks to nanoseconds.
      .longest_gap_ns = static_cast<std::uint64_t>(
          static_cast<double>(longest_gap_.load(std::memory_order_relaxed)) * 1e9 /
          static_cast<double>(ticks_per_second_)),
    };
  }

} // namespace oryx::net
