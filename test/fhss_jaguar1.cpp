/*
g++ -std=c++20 -O2 fhss_jaguar1.cpp -I../devourer/src ../devourer/build/libdevourer.a $(pkg-config --cflags --libs libusb-1.0) -lpthread -o fhss_jaguar1

sans ordre de démarrage

./fhss_jaguar1 --mode rx --dev 0 1> rx_traces.jsonl

./fhss_jaguar1 --mode tx --dev 0 1> tx_traces.jsonl

*/
#include <libusb-1.0/libusb.h>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "DeviceConfig.h"
#include "IRadio.h"
#include "RxPacket.h"
#include "WiFiDriver.h"
#include "logger.h"

constexpr uint32_t kHeartbeatMagic   = 0x48424648; // "HBFH"
constexpr uint8_t  kBurstCount       = 5;
constexpr uint16_t kBurstPeriodUs    = 2000;       // 5 salves espacées de 2 ms
constexpr int      kSlotDwellMs      = 10;         // 10 ms par canal
constexpr int      kInterBandGuardMs = 550;        // Couvre le pic mesuré de 507 ms (IQK)

constexpr uint64_t kSipKey0 = 0x0123456789ABCDEFULL;
constexpr uint64_t kSipKey1 = 0xFEDCBA9876543210ULL;
constexpr uint8_t  kMagicMac[6] = {0x57, 0x42, 0x75, 0x05, 0xd6, 0x00};

struct __attribute__((packed)) RadiotapTxHeader {
    uint8_t  it_version = 0;
    uint8_t  it_pad     = 0;
    uint16_t it_len     = sizeof(RadiotapTxHeader);
    uint32_t it_present = (1u << 15) | (1u << 19);  // TX_FLAGS | MCS
    uint16_t tx_flags   = 0x0008;                   // IEEE80211_RADIOTAP_F_TX_NOACK
    uint8_t  mcs_known  = 0x01 | 0x02 | 0x04 | 0x20; // BW | MCS | GI | STBC
    uint8_t  mcs_flags  = 0x04 | (1u << 5);          // SGI (0x04) + STBC 1-stream (0x20)
    uint8_t  mcs_index  = 3;                         // HT MCS3 (20 MHz, 16-QAM 1/2)
};

struct __attribute__((packed)) HeartbeatPayload {
    uint32_t magic           = kHeartbeatMagic;
    uint32_t cycle_id        = 0;
    uint8_t  slot_idx        = 0;
    uint8_t  burst_idx       = 0;
    uint16_t burst_period_us = kBurstPeriodUs;
    uint8_t  band            = 0; // 0 = 2.4 GHz, 1 = 5 GHz
    uint8_t  channel         = 0;
    uint8_t  stbc_sgi        = 0x24;
    uint8_t  reserved        = 0;
    uint64_t tsf_us          = 0;
};
class BandHopPermuter {
public:
    BandHopPermuter(uint64_t key0, uint64_t key1) : k0_(key0), k1_(key1) {}

    // Slots 0..12 : 13 canaux 2.4 GHz | Slots 13..37 : 25 canaux 5 GHz
    std::vector<uint8_t> build_cycle_plan(uint32_t cycle_id) const {
        std::vector<uint8_t> ch_2g4 = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13};
        std::vector<uint8_t> ch_5g  = {
            36, 40, 44, 48, 52, 56, 60, 64,
            100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
            149, 153, 157, 161, 165
        };

        shuffle_band(ch_2g4, cycle_id, 0);
        shuffle_band(ch_5g,  cycle_id, 1);

        std::vector<uint8_t> plan;
        plan.reserve(38);
        plan.insert(plan.end(), ch_2g4.begin(), ch_2g4.end());
        plan.insert(plan.end(), ch_5g.begin(), ch_5g.end());
        return plan;
    }

private:
    uint64_t k0_, k1_;

    static inline uint64_t rotl64(uint64_t x, int b) {
        return (x << b) | (x >> (64 - b));
    }

    uint64_t siphash24(uint64_t m0, uint64_t m1) const {
        uint64_t v0 = k0_ ^ 0x736f6d6570736575ULL;
        uint64_t v1 = k1_ ^ 0x646f72616e646f6dULL;
        uint64_t v2 = k0_ ^ 0x6c7967656e657261ULL;
        uint64_t v3 = k1_ ^ 0x7465646279746573ULL;

        auto sipround = [&]() {
            v0 += v1; v1 = rotl64(v1, 13); v1 ^= v0; v0 = rotl64(v0, 32);
            v2 += v3; v3 = rotl64(v3, 16); v3 ^= v2;
            v0 += v3; v3 = rotl64(v3, 21); v3 ^= v0;
            v2 += v1; v1 = rotl64(v1, 17); v1 ^= v2; v2 = rotl64(v2, 32);
        };

        v3 ^= m0; sipround(); sipround(); v0 ^= m0;
        v3 ^= m1; sipround(); sipround(); v0 ^= m1;

        const uint64_t b = 16ULL << 56;
        v3 ^= b; sipround(); sipround(); v0 ^= b;

        v2 ^= 0xff;
        sipround(); sipround(); sipround(); sipround();
        return v0 ^ v1 ^ v2 ^ v3;
    }

    void shuffle_band(std::vector<uint8_t>& list, uint32_t cycle_id, uint32_t band_id) const {
        const uint64_t domain = (static_cast<uint64_t>(cycle_id) << 32) | band_id;
        for (size_t i = list.size() - 1; i > 0; --i) {
            uint64_t rnd = siphash24(domain, static_cast<uint64_t>(i));
            uint32_t bound = static_cast<uint32_t>(i + 1);
            uint32_t j = static_cast<uint32_t>(
                (static_cast<__uint128_t>(static_cast<uint32_t>(rnd)) * bound) >> 32);
            std::swap(list[i], list[j]);
        }
    }
};

inline void tune_channel_band_aware(IRadio* radio, uint8_t target_ch, int& current_band) {
    int target_band = (target_ch <= 14) ? 0 : 1;

    if (target_band != current_band) {
        SelectedChannel sc{};
        sc.Channel       = target_ch;
        sc.ChannelOffset = 0;
        sc.ChannelWidth  = CHANNEL_WIDTH_20;
        radio->SetMonitorChannel(sc);
        current_band = target_band;
        return;
    }

    radio->FastRetune(target_ch, /*cache_rf=*/true);
}
void run_tx_mode(IRadio* radio, std::atomic<bool>& running) {
    BandHopPermuter permuter(kSipKey0, kSipKey1);

    int current_band = 0;
    SelectedChannel init_ch{};
    init_ch.Channel       = 1;
    init_ch.ChannelOffset = 0;
    init_ch.ChannelWidth  = CHANNEL_WIDTH_20;
    radio->InitWrite(init_ch);
    radio->SetCcaMode(true); // Désactive le CSMA/CA pour des salves sans latence

    std::vector<uint8_t> pkt(sizeof(RadiotapTxHeader) + 24 + sizeof(HeartbeatPayload), 0);
    auto* rt = reinterpret_cast<RadiotapTxHeader*>(pkt.data());
    rt->mcs_index = 3; // HT MCS3 + STBC + SGI (0x24)

    uint8_t* dot11 = pkt.data() + sizeof(RadiotapTxHeader);
    dot11[0] = 0x08; // Frame Control: Data
    dot11[1] = 0x00;
    std::memset(dot11 + 4, 0xff, 6);        // DA: Broadcast
    std::memcpy(dot11 + 10, kMagicMac, 6);  // SA
    std::memcpy(dot11 + 16, kMagicMac, 6);  // BSSID

    auto* hb = reinterpret_cast<HeartbeatPayload*>(dot11 + 24);
    uint32_t cycle_id  = 0;
    uint16_t dot11_seq = 0;
    uint64_t total_injected = 0;

    const auto slot_dwell_time  = std::chrono::milliseconds(kSlotDwellMs);
    const auto inter_band_guard = std::chrono::milliseconds(kInterBandGuardMs);

    std::cerr << "[TX] Démarrage FHSS 38 canaux (STBC+SGI, rafale "
              << static_cast<int>(kBurstCount) << "x" << kBurstPeriodUs << "us)\n";

    while (running.load()) {
        std::vector<uint8_t> hop_plan = permuter.build_cycle_plan(cycle_id);

        for (uint8_t slot = 0; slot < hop_plan.size() && running.load(); ++slot) {
            uint8_t ch = hop_plan[slot];
            int target_band = (ch <= 14) ? 0 : 1;
            bool band_changed = (target_band != current_band);

            auto t_step_start = std::chrono::steady_clock::now();

            tune_channel_band_aware(radio, ch, current_band);

            if (band_changed) {
                std::this_thread::sleep_until(t_step_start + inter_band_guard);
            }

            auto t_slot_start = std::chrono::steady_clock::now();

            for (uint8_t b = 0; b < kBurstCount; ++b) {
                if (b > 0) {
                    std::this_thread::sleep_until(
                        t_slot_start + std::chrono::microseconds(b * kBurstPeriodUs));
                }

                uint64_t hw_tsf = 0;
                try {
                    hw_tsf = radio->ReadTsf();
                } catch (...) {
                    hw_tsf = 0;
                }

                uint16_t seq_ctrl = static_cast<uint16_t>((dot11_seq++ & 0x0FFF) << 4);
                dot11[22] = static_cast<uint8_t>(seq_ctrl & 0xFF);
                dot11[23] = static_cast<uint8_t>((seq_ctrl >> 8) & 0xFF);

                hb->magic           = kHeartbeatMagic;
                hb->cycle_id        = cycle_id;
                hb->slot_idx        = slot;
                hb->burst_idx       = b;
                hb->burst_period_us = kBurstPeriodUs;
                hb->band            = static_cast<uint8_t>(current_band);
                hb->channel         = ch;
                hb->stbc_sgi        = rt->mcs_flags;
                hb->tsf_us          = hw_tsf;

                radio->send_packet(pkt.data(), pkt.size());
                ++total_injected;
            }

            auto step_us = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - t_step_start).count();

            std::cerr << "[TX-FHSS] cycle=" << cycle_id
                      << " slot=" << static_cast<int>(slot) << "/37"
                      << " band=" << (current_band == 0 ? "2.4G" : "5G")
                      << " ch=" << static_cast<int>(ch)
                      << " step_us=" << step_us << "\n";

            std::this_thread::sleep_until(t_slot_start + slot_dwell_time);
        }

        std::cerr << "[TX-STATS] cycle=" << cycle_id
                  << " injected=" << total_injected << "\n";
        ++cycle_id;
    }
}
namespace {

enum class RxState { ACQUIRING, LOCKED };

std::atomic<uint64_t> g_raw_rx_pkts{0};
std::atomic<uint64_t> g_crc_err_pkts{0};

struct ChannelMetrics {
    std::atomic<uint32_t> rx_pkts{0};
    std::atomic<uint8_t>  rssi_a{0};
    std::atomic<uint8_t>  rssi_b{0};
    std::atomic<int8_t>   snr_a{0};
    std::atomic<int8_t>   snr_b{0};
    std::atomic<uint8_t>  stbc{0};
    std::atomic<uint8_t>  sgi{0};
};

struct SyncContext {
    std::atomic<RxState>  state{RxState::ACQUIRING};
    std::atomic<uint32_t> seq_gen{0};
    uint32_t locked_cycle = 0;
    uint8_t  locked_slot  = 0;
    uint8_t  last_ch      = 0;
    uint8_t  rx_stbc      = 0;
    uint8_t  rx_sgi       = 0;
    uint8_t  rssi_a       = 0;
    uint8_t  rssi_b       = 0;
    int8_t   snr_a        = 0;
    int8_t   snr_b        = 0;
    uint64_t last_tx_tsf  = 0;
    int64_t  slot_t0_ns   = 0;
    int64_t  last_rx_ns   = 0;
    ChannelMetrics ch_stats[200];
};

void handle_rx_packet(const Packet& pkt, SyncContext& sync) {
    if (pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX) return;
    if (pkt.RxAtrib.crc_err) {
        g_crc_err_pkts.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    uint64_t n = g_raw_rx_pkts.fetch_add(1, std::memory_order_relaxed);

    // Affiche la structure du 1er et du 50e paquet reçu pour diagnostic immédiat
    if ((n == 0 || n == 50) && pkt.Data.size() >= 24) {
        std::cerr << "[RX-PROBE] pkt#" << n << " len=" << pkt.Data.size()
                  << " fc=0x" << std::hex << (int)pkt.Data[0] << (int)pkt.Data[1]
                  << " sa=" << (int)pkt.Data[10] << ":" << (int)pkt.Data[11] << ":" << (int)pkt.Data[12]
                  << std::dec << " rssi=" << (int)pkt.RxAtrib.rssi[0] << "/" << (int)pkt.RxAtrib.rssi[1] << "\n";
    }

    if (pkt.Data.size() < 24 + sizeof(HeartbeatPayload)) return;

    // Recherche du magic "HBFH" (0x48424648) aux offsets 24 (Data 802.11) ou 26 (QoS Data)
    const HeartbeatPayload* hb = nullptr;
    for (size_t offset : {24, 26}) {
        if (pkt.Data.size() >= offset + sizeof(HeartbeatPayload)) {
            const auto* candidate = reinterpret_cast<const HeartbeatPayload*>(pkt.Data.data() + offset);
            if (candidate->magic == kHeartbeatMagic) {
                hb = candidate;
                break;
            }
        }
    }
    if (!hb) return;

    auto now = std::chrono::steady_clock::now();
    int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        now.time_since_epoch()).count();
    int64_t offset_ns = static_cast<int64_t>(hb->burst_idx) * hb->burst_period_us * 1000LL;

    if (hb->channel < 200) {
        auto& m = sync.ch_stats[hb->channel];
        m.rx_pkts.fetch_add(1, std::memory_order_relaxed);
        m.rssi_a.store(pkt.RxAtrib.rssi[0], std::memory_order_relaxed);
        m.rssi_b.store(pkt.RxAtrib.rssi[1], std::memory_order_relaxed);
        m.snr_a.store(pkt.RxAtrib.snr[0], std::memory_order_relaxed);
        m.snr_b.store(pkt.RxAtrib.snr[1], std::memory_order_relaxed);
        m.stbc.store(pkt.RxAtrib.stbc, std::memory_order_relaxed);
        m.sgi.store(pkt.RxAtrib.sgi, std::memory_order_relaxed);
    }

    uint32_t g = sync.seq_gen.load(std::memory_order_relaxed);
    sync.seq_gen.store(g + 1, std::memory_order_release);

    sync.locked_cycle = hb->cycle_id;
    sync.locked_slot  = hb->slot_idx;
    sync.last_ch      = hb->channel;
    sync.rx_stbc      = pkt.RxAtrib.stbc;
    sync.rx_sgi       = pkt.RxAtrib.sgi;
    sync.rssi_a       = pkt.RxAtrib.rssi[0];
    sync.rssi_b       = pkt.RxAtrib.rssi[1];
    sync.snr_a        = pkt.RxAtrib.snr[0];
    sync.snr_b        = pkt.RxAtrib.snr[1];
    sync.last_tx_tsf  = hb->tsf_us;
    sync.slot_t0_ns   = now_ns - offset_ns;
    sync.last_rx_ns   = now_ns;

    sync.seq_gen.store(g + 2, std::memory_order_release);
    sync.state.store(RxState::LOCKED, std::memory_order_release);
}

void print_cycle_rssi_summary(uint32_t cycle, SyncContext& sync) {
    const std::vector<uint8_t> all_channels = {
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13,
        36, 40, 44, 48, 52, 56, 60, 64,
        100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
        149, 153, 157, 161, 165
    };

    uint32_t total_rx = 0;
    uint32_t active_ch = 0;
    uint32_t sum_rssi_a = 0, sum_rssi_b = 0;

    std::cerr << "\n=== [RX-STATS] Fin Cycle " << cycle << " (38 canaux) ===\n";
    for (uint8_t ch : all_channels) {
        auto& m = sync.ch_stats[ch];
        uint32_t cnt = m.rx_pkts.exchange(0, std::memory_order_relaxed);
        uint8_t ra   = m.rssi_a.load(std::memory_order_relaxed);
        uint8_t rb   = m.rssi_b.load(std::memory_order_relaxed);
        int8_t  sa   = m.snr_a.load(std::memory_order_relaxed);
        int8_t  sb   = m.snr_b.load(std::memory_order_relaxed);

        if (cnt > 0) {
            ++active_ch;
            total_rx   += cnt;
            sum_rssi_a += ra;
            sum_rssi_b += rb;
        }

        std::cerr << "  CH " << static_cast<int>(ch)
                  << " (" << (ch <= 14 ? "2.4G" : "5G  ") << ") : "
                  << cnt << "/" << static_cast<int>(kBurstCount) << " pkts | "
                  << "RSSI A/B=" << static_cast<int>(ra) << "/" << static_cast<int>(rb) << " | "
                  << "SNR A/B=" << static_cast<int>(sa) << "/" << static_cast<int>(sb) << " dB\n";
    }

    int avg_ra = active_ch ? static_cast<int>(sum_rssi_a / active_ch) : 0;
    int avg_rb = active_ch ? static_cast<int>(sum_rssi_b / active_ch) : 0;
    std::cerr << "  -> Canaux reçus: " << active_ch << "/38 | "
              << "Paquets totaux: " << total_rx << "/190 | "
              << "RSSI moyen A/B: " << avg_ra << "/" << avg_rb << "\n\n";
}
void run_active_hunt(IRadio* radio, int& current_band, SyncContext& sync, std::atomic<bool>& running) {
    const std::vector<uint8_t> ch_2g4 = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13};
    const std::vector<uint8_t> ch_5g  = {
        36, 40, 44, 48, 52, 56, 60, 64,
        100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
        149, 153, 157, 161, 165
    };

    std::minstd_rand rng(static_cast<uint32_t>(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    std::uniform_int_distribution<int> jitter_us(0, 800);

    const auto band_hunt_budget = std::chrono::milliseconds(2500);
    const auto hunt_step_time   = std::chrono::microseconds(6000);

    while (running.load() && sync.state.load(std::memory_order_acquire) == RxState::ACQUIRING) {
        const auto& active_list = (current_band == 0) ? ch_2g4 : ch_5g;
        auto band_start = std::chrono::steady_clock::now();
        size_t idx = 0;

        std::cerr << "[RX-HUNT] Chasse active sur bande "
                  << (current_band == 0 ? "2.4 GHz" : "5 GHz") << "\n";

        while (running.load() && sync.state.load(std::memory_order_acquire) == RxState::ACQUIRING) {
            auto now = std::chrono::steady_clock::now();
            if (now - band_start >= band_hunt_budget) {
                int next_band = (current_band == 0) ? 1 : 0;
                uint8_t entry_ch = (next_band == 0) ? ch_2g4[0] : ch_5g[0];
                std::cerr << "[RX-HUNT] Bascule bande -> "
                          << (next_band == 0 ? "2.4 GHz" : "5 GHz")
                          << " (raw_rx=" << g_raw_rx_pkts.load()
                          << " crc_err=" << g_crc_err_pkts.load() << ")\n";
                tune_channel_band_aware(radio, entry_ch, current_band);
                break;
            }

            uint8_t target_ch = active_list[idx];
            idx = (idx + 1) % active_list.size();

            radio->FastRetune(target_ch, /*cache_rf=*/true);

            auto step_end = now + hunt_step_time + std::chrono::microseconds(jitter_us(rng));
            while (running.load() && std::chrono::steady_clock::now() < step_end) {
                if (sync.state.load(std::memory_order_acquire) == RxState::LOCKED) {
                    return;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
        }
    }
}

} // namespace

void run_rx_mode(IRadio* radio, std::atomic<bool>& running) {
    BandHopPermuter permuter(kSipKey0, kSipKey1);
    SyncContext sync;

    int current_band = 0;
    SelectedChannel init_ch{};
    init_ch.Channel       = 1;
    init_ch.ChannelOffset = 0;
    init_ch.ChannelWidth  = CHANNEL_WIDTH_20;
    radio->InitWrite(init_ch);

    std::thread rx_reader([&]() {
        radio->StartRxLoop([&](const Packet& pkt) {
            handle_rx_packet(pkt, sync);
        });
    });

    const auto slot_dwell_time  = std::chrono::milliseconds(kSlotDwellMs);
    const auto inter_band_guard = std::chrono::milliseconds(kInterBandGuardMs);

    auto read_sync_snapshot = [&](uint32_t& c, uint8_t& s, uint8_t& ch,
                                  uint8_t& stbc, uint8_t& sgi,
                                  uint8_t& ra, uint8_t& rb, int8_t& sa, int8_t& sb,
                                  int64_t& t0_ns, int64_t& rx_ns) {
        uint32_t g1, g2;
        do {
            g1 = sync.seq_gen.load(std::memory_order_acquire);
            if (g1 & 1) continue;
            c     = sync.locked_cycle;
            s     = sync.locked_slot;
            ch    = sync.last_ch;
            stbc  = sync.rx_stbc;
            sgi   = sync.rx_sgi;
            ra    = sync.rssi_a;
            rb    = sync.rssi_b;
            sa    = sync.snr_a;
            sb    = sync.snr_b;
            t0_ns = sync.slot_t0_ns;
            rx_ns = sync.last_rx_ns;
            g2    = sync.seq_gen.load(std::memory_order_acquire);
        } while (g1 != g2);
    };

    while (running.load()) {
        if (sync.state.load(std::memory_order_acquire) == RxState::ACQUIRING) {
            run_active_hunt(radio, current_band, sync, running);
            if (!running.load()) break;
        }

        uint32_t cycle = 0;
        uint8_t  slot = 0, ch = 0, stbc = 0, sgi = 0, ra = 0, rb = 0;
        int8_t   sa = 0, sb = 0;
        int64_t  t0_ns = 0, last_rx_ns = 0;
        read_sync_snapshot(cycle, slot, ch, stbc, sgi, ra, rb, sa, sb, t0_ns, last_rx_ns);

        auto anchor_t0 = std::chrono::steady_clock::time_point(std::chrono::nanoseconds(t0_ns));
        std::cerr << "[RX-LOCK] Accroché cycle=" << cycle
                  << " slot=" << static_cast<int>(slot)
                  << " ch=" << static_cast<int>(ch)
                  << " STBC=" << static_cast<int>(stbc)
                  << " SGI=" << static_cast<int>(sgi)
                  << " RSSI_AB=" << static_cast<int>(ra) << "/" << static_cast<int>(rb)
                  << " SNR_AB=" << static_cast<int>(sa) << "/" << static_cast<int>(sb) << "dB\n";

        while (running.load() && sync.state.load(std::memory_order_acquire) == RxState::LOCKED) {
            std::vector<uint8_t> hop_plan = permuter.build_cycle_plan(cycle);

            for (; slot < hop_plan.size() && running.load(); ++slot) {
                uint32_t snap_c = 0;
                uint8_t  snap_s = 0, snap_ch = 0, snap_stbc = 0, snap_sgi = 0, snap_ra = 0, snap_rb = 0;
                int8_t   snap_sa = 0, snap_sb = 0;
                int64_t  snap_t0_ns = 0, snap_rx_ns = 0;
                read_sync_snapshot(snap_c, snap_s, snap_ch, snap_stbc, snap_sgi,
                                   snap_ra, snap_rb, snap_sa, snap_sb, snap_t0_ns, snap_rx_ns);

                if (snap_c == cycle && snap_s == slot) {
                    anchor_t0 = std::chrono::steady_clock::time_point(
                        std::chrono::nanoseconds(snap_t0_ns));
                }

                auto last_rx_tp = std::chrono::steady_clock::time_point(
                    std::chrono::nanoseconds(snap_rx_ns));

                if (std::chrono::steady_clock::now() - last_rx_tp > std::chrono::milliseconds(3000)) {
                    std::cerr << "[RX-LOST] Perte de signal -> retour chasse active\n";
                    sync.state.store(RxState::ACQUIRING, std::memory_order_release);
                    break;
                }

                if (slot == 37) {
                    print_cycle_rssi_summary(cycle, sync);
                }

                uint8_t  next_slot  = (slot + 1) % 38;
                uint32_t next_cycle = (next_slot == 0) ? (cycle + 1) : cycle;
                auto next_plan = (next_cycle == cycle)
                                     ? hop_plan
                                     : permuter.build_cycle_plan(next_cycle);

                uint8_t next_ch      = next_plan[next_slot];
                int     next_band    = (next_ch <= 14) ? 0 : 1;
                bool    band_changed = (next_band != current_band);

                std::this_thread::sleep_until(
                    anchor_t0 + slot_dwell_time - std::chrono::microseconds(300));
                anchor_t0 += slot_dwell_time;

                tune_channel_band_aware(radio, next_ch, current_band);

                if (band_changed) {
                    anchor_t0 += inter_band_guard;
                }
            }
            slot = 0;
            ++cycle;
        }
    }

    radio->StopRxLoop();
    if (rx_reader.joinable()) rx_reader.join();
}
namespace {
std::atomic<bool> g_running{true};
void signal_handler(int) { g_running.store(false); }

libusb_device_handle* open_jaguar1_by_index(libusb_context* ctx, int target_idx) {
    libusb_device** list = nullptr;
    ssize_t cnt = libusb_get_device_list(ctx, &list);
    libusb_device_handle* found_handle = nullptr;
    int match_idx = 0;

    for (ssize_t i = 0; i < cnt; ++i) {
        libusb_device_descriptor desc{};
        if (libusb_get_device_descriptor(list[i], &desc) == 0 &&
            desc.idVendor == 0x0b05 && desc.idProduct == 0x17d2) {
            if (match_idx == target_idx) {
                libusb_open(list[i], &found_handle);
                break;
            }
            ++match_idx;
        }
    }
    libusb_free_device_list(list, 1);
    return found_handle;
}
} // namespace

int main(int argc, char** argv) {
    std::string mode = "tx";
    int dev_index = 0;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--mode" && i + 1 < argc) mode = argv[++i];
        else if (arg == "--dev" && i + 1 < argc) dev_index = std::stoi(argv[++i]);
    }

    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    libusb_context* ctx = nullptr;
    libusb_init(&ctx);

    libusb_device_handle* handle = open_jaguar1_by_index(ctx, dev_index);
    if (!handle) {
        std::cerr << "Erreur : adaptateur Jaguar1 (0b05:17d2) #" << dev_index << " introuvable.\n";
        libusb_exit(ctx);
        return 1;
    }

    if (libusb_kernel_driver_active(handle, 0) == 1) {
        libusb_detach_kernel_driver(handle, 0);
    }
    libusb_claim_interface(handle, 0);

    auto logger = std::make_shared<Logger>();
    logger->set_level(Logger::Level::Debug);

    devourer::DeviceConfig cfg;
    cfg.debug.log_writes = true;
    cfg.tx.report = (mode == "tx") ? kBurstCount : 0;

    WiFiDriver driver(logger);
    auto radio = driver.CreateRadio(handle, ctx, nullptr, cfg);

    if (mode == "tx") {
        radio->SetTxPowerOffsetQdb(-40); // -10 dB pour éviter la saturation LNA sur banc
    }

    auto caps = radio->GetAdapterCaps();
    std::cerr << "[INIT] Mode=" << mode << " Dev=#" << dev_index
              << " Chip=" << caps.chip_name
              << " STBC=" << caps.tx.stbc_ok
              << " SGI=" << caps.tx.sgi_ok
              << " NSS=" << static_cast<int>(caps.tx.n_ss) << "\n";

    if (mode == "tx") {
        run_tx_mode(radio.get(), g_running);
    } else if (mode == "rx") {
        run_rx_mode(radio.get(), g_running);
    } else {
        std::cerr << "Usage : " << argv[0] << " --mode <tx|rx> [--dev <index>]\n";
    }

    radio->Stop();

    libusb_release_interface(handle, 0);
    libusb_close(handle);
    libusb_exit(ctx);
    return 0;
}

