/*
g++ -std=c++20 -O3 fhss_jaguar1.cpp -I../devourer/src -I ../devourer/examples/common ../devourer/build/libdevourer.a $(pkg-config --cflags --libs libusb-1.0) -lpthread -o fhss_jaguar1

sans ordre de démarrage

./fhss_jaguar1 tx 
=> trace_tx.jsonl
(./fhss_jaguar1 tx /tmp/my_tx_run.jsonl)

./fhss_jaguar1 rx 
=> trace_rx.jsonl
(./fhss_jaguar1 rx /tmp/my_rx_run.jsonl)

*/
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include <libusb-1.0/libusb.h>

#include "DeviceConfig.h"
#include "DeviceSession.h"
#include "IRadio.h"
#include "RxPacket.h"
#include "SignalStop.h"
#include "UsbOpen.h"
#include "WiFiDriver.h"
#include "logger.h"

constexpr size_t BAND_24G_COUNT = 13;
constexpr size_t BAND_5G_COUNT  = 25;
constexpr size_t TOTAL_CHANNELS = BAND_24G_COUNT + BAND_5G_COUNT;

struct ChannelEntry {
    uint8_t  ieee_chan;
    uint16_t freq_mhz;
    uint8_t  band_id; // 0 = 2.4 GHz, 1 = 5 GHz
};

static constexpr ChannelEntry CHANNEL_TABLE[TOTAL_CHANNELS] = {
    // Bande 0 : 2,4 GHz (13 canaux - 20 MHz)
    {1, 2412, 0}, {2, 2417, 0}, {3, 2422, 0}, {4, 2427, 0}, {5, 2432, 0},
    {6, 2437, 0}, {7, 2442, 0}, {8, 2447, 0}, {9, 2452, 0}, {10, 2457, 0},
    {11, 2462, 0}, {12, 2467, 0}, {13, 2472, 0},

    // Bande 1 : 5 GHz (25 canaux - 20 MHz)
    {36, 5180, 1}, {40, 5200, 1}, {44, 5220, 1}, {48, 5240, 1},
    {52, 5260, 1}, {56, 5280, 1}, {60, 5300, 1}, {64, 5320, 1},
    {100, 5500, 1}, {104, 5520, 1}, {108, 5540, 1}, {112, 5560, 1},
    {116, 5580, 1}, {120, 5600, 1}, {124, 5620, 1}, {128, 5640, 1},
    {132, 5660, 1}, {136, 5680, 1}, {140, 5700, 1}, {144, 5720, 1},
    {149, 5745, 1}, {153, 5765, 1}, {157, 5785, 1}, {161, 5805, 1},
    {165, 5825, 1}
};
class JsonTraceLogger {
public:
    explicit JsonTraceLogger(const char *filepath) {
        _fp = std::fopen(filepath, "w");
        if (!_fp) {
            std::fprintf(stderr, "[ERR] Impossible d'ouvrir le fichier JSON %s\n", filepath);
        }
    }

    ~JsonTraceLogger() {
        if (_fp) {
            std::fflush(_fp);
            std::fclose(_fp);
        }
    }

    uint64_t NowUs() const {
        auto now = std::chrono::steady_clock::now().time_since_epoch();
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(now).count());
    }

    template <typename... Args>
    void WriteEvent(const char *fmt, Args... args) {
        if (!_fp) return;
        std::lock_guard<std::mutex> lk(_mu);
        std::fprintf(_fp, fmt, args...);
        std::fflush(_fp);
    }

private:
    std::FILE *_fp = nullptr;
    std::mutex _mu;
};

static inline uint64_t rotl64(uint64_t x, int b) {
    return (x << b) | (x >> (64 - b));
}

#define SIPROUND do { \
    v0 += v1; v1 = rotl64(v1, 13); v1 ^= v0; v0 = rotl64(v0, 32); \
    v2 += v3; v3 = rotl64(v3, 16); v3 ^= v2; \
    v0 += v3; v3 = rotl64(v3, 21); v3 ^= v0; \
    v2 += v1; v1 = rotl64(v1, 17); v1 ^= v2; v2 = rotl64(v2, 32); \
} while (0)

static uint64_t siphash24(uint64_t k0, uint64_t k1, uint64_t cycle_id, uint64_t band_id, uint64_t step) {
    uint64_t v0 = 0x736f6d6570736575ULL ^ k0;
    uint64_t v1 = 0x646f72616e646f6dULL ^ k1;
    uint64_t v2 = 0x6c7967656e657261ULL ^ k0;
    uint64_t v3 = 0x7465646279746573ULL ^ k1;

    uint64_t m0 = cycle_id;
    uint64_t m1 = (band_id << 32) | (step & 0xFFFFFFFFULL);
    uint64_t b  = static_cast<uint64_t>(16) << 56;

    v3 ^= m0; SIPROUND; SIPROUND; v0 ^= m0;
    v3 ^= m1; SIPROUND; SIPROUND; v0 ^= m1;
    v3 ^= b;  SIPROUND; SIPROUND; v0 ^= b;

    v2 ^= 0xff;
    SIPROUND; SIPROUND; SIPROUND; SIPROUND;
    return (v0 ^ v1) ^ (v2 ^ v3);
}

class FhssSequenceEngine {
public:
    FhssSequenceEngine(uint64_t k0, uint64_t k1) : _k0(k0), _k1(k1) {}

    void BuildCycleSequence(uint64_t cycle_id, uint8_t out_seq[TOTAL_CHANNELS]) const {
        uint8_t idx_24g[BAND_24G_COUNT];
        uint8_t idx_5g[BAND_5G_COUNT];

        for (uint8_t i = 0; i < BAND_24G_COUNT; ++i) idx_24g[i] = i;
        for (uint8_t i = 0; i < BAND_5G_COUNT; ++i)  idx_5g[i]  = static_cast<uint8_t>(BAND_24G_COUNT + i);

        // Mélange strict des 13 premiers slots (Bande 0 : 2,4 GHz)
        for (int i = static_cast<int>(BAND_24G_COUNT) - 1; i > 0; --i) {
            uint64_t rnd = siphash24(_k0, _k1, cycle_id, 0, static_cast<uint64_t>(i));
            int j = static_cast<int>(rnd % static_cast<uint64_t>(i + 1));
            std::swap(idx_24g[i], idx_24g[j]);
        }

        // Mélange strict des 25 slots suivants (Bande 1 : 5 GHz)
        for (int i = static_cast<int>(BAND_5G_COUNT) - 1; i > 0; --i) {
            uint64_t rnd = siphash24(_k0, _k1, cycle_id, 1, static_cast<uint64_t>(i));
            int j = static_cast<int>(rnd % static_cast<uint64_t>(i + 1));
            std::swap(idx_5g[i], idx_5g[j]);
        }

        std::memcpy(&out_seq[0], idx_24g, BAND_24G_COUNT);
        std::memcpy(&out_seq[BAND_24G_COUNT], idx_5g, BAND_5G_COUNT);
    }

private:
    uint64_t _k0;
    uint64_t _k1;
};
#pragma pack(push, 1)
struct RadiotapHtStbcSgi {
    uint8_t  it_version = 0;
    uint8_t  it_pad     = 0;
    uint16_t it_len     = sizeof(RadiotapHtStbcSgi);
    uint32_t it_present = (1U << 19); // IEEE80211_RADIOTAP_MCS
    uint8_t  mcs_known  = 0x01 | 0x02 | 0x04 | 0x20; // BW | MCS | GI | STBC
    uint8_t  mcs_flags  = 0x04 | 0x20;              // 20 MHz | Short GI | STBC 1-stream
    uint8_t  mcs_index  = 1;                        // MCS 1 (QPSK 1/2)
};

struct HeartbeatPayload {
    uint32_t magic     = 0x4A473148; // "JG1H"
    uint64_t cycle_id  = 0;
    uint8_t  slot_idx  = 0;
    uint8_t  band_id   = 0;
    uint8_t  ieee_chan = 0;
};

struct HeartbeatFrame {
    RadiotapHtStbcSgi rtap;
    uint8_t  fc[2]    = {0x08, 0x00};
    uint16_t duration = 0;
    uint8_t  addr1[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    uint8_t  addr2[6] = {0x02, 0x4A, 0x47, 0x01, 0x00, 0x01};
    uint8_t  addr3[6] = {0x02, 0x4A, 0x47, 0x01, 0x00, 0x01};
    uint16_t seq_ctrl = 0;
    HeartbeatPayload body;
};
#pragma pack(pop)
class Jaguar1FhssTransceiver {
public:
    Jaguar1FhssTransceiver(IRadio &radio, JsonTraceLogger &logger, uint64_t k0, uint64_t k1)
        : _radio(radio), _log(logger), _engine(k0, k1) {}

    bool VerifyHardwareCaps(const char *role) {
        auto caps = _radio.GetAdapterCaps();
        auto tx_caps = _radio.GetTxCaps();
        auto rx_paths = _radio.GetActiveRxPaths();

        _log.WriteEvent(
            "{\"ts_us\":%llu,\"role\":\"%s\",\"event\":\"caps\",\"chip\":\"%s\","
            "\"fast_retune\":%s,\"stbc\":%s,\"sgi\":%s,\"tx_chains\":%u,\"rx_chains\":%u,\"rx_mask\":%u}\n",
            static_cast<unsigned long long>(_log.NowUs()),
            role,
            caps.chip_name ? caps.chip_name : "unknown",
            caps.fastretune_ok ? "true" : "false",
            tx_caps.stbc_ok ? "true" : "false",
            tx_caps.sgi_ok ? "true" : "false",
            caps.tx_chains,
            caps.rx_chains,
            rx_paths.active_mask);

        return tx_caps.stbc_ok && tx_caps.sgi_ok;
    }

    void RunTx(std::chrono::microseconds slot_duration) {
        uint64_t cycle_id = 1;
        uint8_t seq[TOTAL_CHANNELS];

        while (!_stop.load(std::memory_order_acquire)) {
            _engine.BuildCycleSequence(cycle_id, seq);
            auto band_epoch = std::chrono::steady_clock::now();
            uint64_t band_slot_offset = 0;

            for (uint8_t slot = 0; slot < TOTAL_CHANNELS && !_stop.load(std::memory_order_acquire); ++slot) {
                const auto &ch = CHANNEL_TABLE[seq[slot]];
                auto t0 = std::chrono::steady_clock::now();
                _radio.FastRetune(ch.ieee_chan, true);
                auto retune_us = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0).count();

                // Recale la grille temporelle de la bande dès que les 2 sauts lents initiaux sont passés
                if (slot == 0 || slot == 1 || slot == BAND_24G_COUNT || slot == (BAND_24G_COUNT + 1)) {
                    band_epoch = std::chrono::steady_clock::now();
                    band_slot_offset = 0;
                }

                HeartbeatFrame hb;
                hb.body.cycle_id  = cycle_id;
                hb.body.slot_idx  = slot;
                hb.body.band_id   = ch.band_id;
                hb.body.ieee_chan = ch.ieee_chan;

                bool ok = _radio.send_packet(reinterpret_cast<const uint8_t *>(&hb), sizeof(hb));

                _log.WriteEvent(
                    "{\"ts_us\":%llu,\"role\":\"tx\",\"event\":\"hop_tx\",\"cycle\":%llu,"
                    "\"band\":\"%s\",\"slot\":%u,\"ch\":%u,\"freq_mhz\":%u,"
                    "\"retune_us\":%lld,\"bw_mhz\":20,\"stbc\":true,\"sgi\":true,\"hb_sent\":%s}\n",
                    static_cast<unsigned long long>(_log.NowUs()),
                    static_cast<unsigned long long>(cycle_id),
                    (ch.band_id == 0) ? "2.4G" : "5.0G",
                    slot, ch.ieee_chan, ch.freq_mhz,
                    static_cast<long long>(retune_us),
                    ok ? "true" : "false");

                ++band_slot_offset;
                std::this_thread::sleep_until(band_epoch + slot_duration * band_slot_offset);
            }
            ++cycle_id;
        }
    }
    void RunRx(std::chrono::microseconds tx_slot_duration) {
        const int64_t slot_us    = tx_slot_duration.count();
        const auto    hunt_dwell = tx_slot_duration / 2;
        constexpr int64_t PRE_ARRIVAL_LEAD_US = 4500;

        _slot_duration_us.store(slot_us, std::memory_order_release);

        std::thread rx_worker([this]() {
            _radio.StartRxLoop([this](const Packet &pkt) {
                this->OnRxPacket(pkt);
            });
        });

        uint8_t  active_band    = 0;
        int      hunt_cursor    = static_cast<int>(BAND_24G_COUNT) - 1;
        uint8_t  sweeps_in_band = 0;
        uint64_t hunt_cycle     = 1;
        uint64_t last_tuned_abs = UINT64_MAX;
        uint8_t  seq[TOTAL_CHANNELS];

        while (!_stop.load(std::memory_order_acquire)) {
            if (_locked.load(std::memory_order_acquire)) {
                const uint64_t anchor_abs  = _anchor_abs_slot.load(std::memory_order_acquire);
                const int64_t  anchor_us   = _anchor_time_us.load(std::memory_order_acquire);
                const int64_t  last_hb_us  = _last_real_hb_us.load(std::memory_order_acquire);
                const int64_t  phase_trim  = _tsfl_phase_err_us.load(std::memory_order_acquire);
                const int64_t  now_us      = static_cast<int64_t>(_log.NowUs());

                // Tolérance de 45 slots (900 ms) pour couvrir la traversée complète + la bascule inter-bandes
                const int64_t since_last_hb_us = (now_us > last_hb_us) ? (now_us - last_hb_us) : 0;
                if (since_last_hb_us > 45 * slot_us) {
                    _locked.store(false, std::memory_order_release);
                    _tsfl_ref_valid.store(false, std::memory_order_release);
                    _waiting_band_entry.store(false, std::memory_order_release);
                    last_tuned_abs = UINT64_MAX;
                    _log.WriteEvent(
                        "{\"ts_us\":%llu,\"role\":\"rx\",\"event\":\"sync_lost\",\"state\":\"hunt\"}\n",
                        static_cast<unsigned long long>(now_us));
                    continue;
                }

                // En embuscade sur le slot d'entrée de bande (slot 2 ou 15) : attend le Heartbeat du TX
                if (_waiting_band_entry.load(std::memory_order_acquire)) {
                    std::this_thread::sleep_for(std::chrono::microseconds(500));
                    continue;
                }

                const int64_t  eff_anchor = anchor_us + phase_trim;
                const int64_t  elapsed_us = (now_us > eff_anchor) ? (now_us - eff_anchor) : 0;
                uint64_t target_abs_slot  = anchor_abs + static_cast<uint64_t>(elapsed_us / slot_us);

                if (target_abs_slot <= anchor_abs || (last_tuned_abs != UINT64_MAX && target_abs_slot <= last_tuned_abs)) {
                    target_abs_slot = (last_tuned_abs != UINT64_MAX && last_tuned_abs >= anchor_abs)
                                          ? (last_tuned_abs + 1)
                                          : (anchor_abs + 1);
                }

                const uint64_t c_id = (target_abs_slot / TOTAL_CHANNELS) + 1;
                const uint8_t  slot = static_cast<uint8_t>(target_abs_slot % TOTAL_CHANNELS);

                // Transition de bande (slot 0 ou 13) : bascule physiquement et se place sur le slot 2 ou 15
                if (slot == 0 || slot == BAND_24G_COUNT) {
                    _engine.BuildCycleSequence(c_id, seq);
                    const uint8_t entry_slot = static_cast<uint8_t>(slot + 2);
                    const auto &ch_first = CHANNEL_TABLE[seq[slot]];
                    const auto &ch_entry = CHANNEL_TABLE[seq[entry_slot]];

                    auto t0 = std::chrono::steady_clock::now();
                    _radio.FastRetune(ch_first.ieee_chan, true);
                    _radio.FastRetune(ch_entry.ieee_chan, true);
                    auto retune_us = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - t0).count();

                    const uint64_t entry_abs_slot = (c_id - 1) * TOTAL_CHANNELS + entry_slot;
                    last_tuned_abs = entry_abs_slot;

                    // Réarme le compteur de garde pour laisser le TX finir sa propre bascule (~250 ms)
                    _last_real_hb_us.store(static_cast<int64_t>(_log.NowUs()), std::memory_order_release);
                    _waiting_band_entry.store(true, std::memory_order_release);

                    _log.WriteEvent(
                        "{\"ts_us\":%llu,\"role\":\"rx\",\"event\":\"hop_band_trap\",\"cycle\":%llu,"
                        "\"band\":\"%s\",\"slot\":%u,\"ch\":%u,\"freq_mhz\":%u,\"retune_us\":%lld}\n",
                        static_cast<unsigned long long>(_log.NowUs()),
                        static_cast<unsigned long long>(c_id),
                        (ch_entry.band_id == 0) ? "2.4G" : "5.0G",
                        entry_slot, ch_entry.ieee_chan, ch_entry.freq_mhz,
                        static_cast<long long>(retune_us));
                    continue;
                }

                const int64_t target_hb_arrival_us = eff_anchor +
                    static_cast<int64_t>((target_abs_slot - anchor_abs) * slot_us);
                const int64_t wake_us = target_hb_arrival_us - PRE_ARRIVAL_LEAD_US;
                const int64_t sleep_us = wake_us - static_cast<int64_t>(_log.NowUs());

                if (sleep_us > 250) {
                    std::this_thread::sleep_for(std::chrono::microseconds(sleep_us));
                }

                _engine.BuildCycleSequence(c_id, seq);
                const auto &ch = CHANNEL_TABLE[seq[slot]];

                auto t0 = std::chrono::steady_clock::now();
                _radio.FastRetune(ch.ieee_chan, true);
                auto retune_us = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0).count();

                last_tuned_abs = target_abs_slot;

                _log.WriteEvent(
                    "{\"ts_us\":%llu,\"role\":\"rx\",\"event\":\"hop_lock\",\"cycle\":%llu,"
                    "\"band\":\"%s\",\"slot\":%u,\"ch\":%u,\"freq_mhz\":%u,"
                    "\"retune_us\":%lld,\"tsfl_phase_err_us\":%lld}\n",
                    static_cast<unsigned long long>(_log.NowUs()),
                    static_cast<unsigned long long>(c_id),
                    (ch.band_id == 0) ? "2.4G" : "5.0G",
                    slot, ch.ieee_chan, ch.freq_mhz,
                    static_cast<long long>(retune_us),
                    static_cast<long long>(phase_trim));
            } else {
                last_tuned_abs = UINT64_MAX;
                _waiting_band_entry.store(false, std::memory_order_release);
                _engine.BuildCycleSequence(hunt_cycle, seq);
                uint8_t seq_pos = static_cast<uint8_t>(hunt_cursor);
                const auto &ch = CHANNEL_TABLE[seq[seq_pos]];

                auto t0 = std::chrono::steady_clock::now();
                _radio.FastRetune(ch.ieee_chan, true);
                auto retune_us = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0).count();

                _log.WriteEvent(
                    "{\"ts_us\":%llu,\"role\":\"rx\",\"event\":\"hop_hunt\",\"band\":\"%s\","
                    "\"sweep\":%u,\"cursor\":%u,\"ch\":%u,\"freq_mhz\":%u,\"retune_us\":%lld}\n",
                    static_cast<unsigned long long>(_log.NowUs()),
                    (active_band == 0) ? "2.4G" : "5.0G",
                    sweeps_in_band + 1, seq_pos, ch.ieee_chan, ch.freq_mhz,
                    static_cast<long long>(retune_us));

                --hunt_cursor;
                if (active_band == 0 && hunt_cursor < 0) {
                    hunt_cursor = static_cast<int>(BAND_24G_COUNT) - 1;
                    if (++sweeps_in_band >= 2) {
                        active_band = 1;
                        hunt_cursor = static_cast<int>(TOTAL_CHANNELS) - 1;
                        sweeps_in_band = 0;
                        ++hunt_cycle;
                    }
                } else if (active_band == 1 && hunt_cursor < static_cast<int>(BAND_24G_COUNT)) {
                    hunt_cursor = static_cast<int>(TOTAL_CHANNELS) - 1;
                    if (++sweeps_in_band >= 2) {
                        active_band = 0;
                        hunt_cursor = static_cast<int>(BAND_24G_COUNT) - 1;
                        sweeps_in_band = 0;
                        ++hunt_cycle;
                    }
                }

                std::this_thread::sleep_until(t0 + hunt_dwell);
            }
        }

        _radio.StopRxLoop();
        if (rx_worker.joinable()) rx_worker.join();
    }

    void Stop() {
        _stop.store(true, std::memory_order_release);
        _radio.StopRxLoop();
    }
private:
    void OnRxPacket(const Packet &pkt) {
        if (pkt.RxAtrib.crc_err || pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX) {
            return;
        }

        size_t mpdu_len = pkt.Data.size();
        if (pkt.RxAtrib.fcs_present && mpdu_len >= 4) {
            mpdu_len -= 4;
        }

        constexpr size_t MAC_HDR_LEN = 24;
        if (mpdu_len < MAC_HDR_LEN + sizeof(HeartbeatPayload)) {
            return;
        }

        HeartbeatPayload hb{};
        std::memcpy(&hb, pkt.Data.data() + MAC_HDR_LEN, sizeof(hb));
        if (hb.magic != 0x4A473148 || hb.cycle_id == 0) {
            return;
        }

        const uint64_t rx_host_us  = _log.NowUs();
        const uint64_t rx_abs_slot = (hb.cycle_id - 1) * TOTAL_CHANNELS + hb.slot_idx;
        const uint32_t hw_tsfl     = pkt.RxAtrib.tsfl;
        const int64_t  slot_us     = _slot_duration_us.load(std::memory_order_acquire);

        const bool was_trapped = _waiting_band_entry.exchange(false, std::memory_order_acq_rel);
        const bool is_band_transition_slot =
            (hb.slot_idx == 0 || hb.slot_idx == 1 ||
             hb.slot_idx == BAND_24G_COUNT || hb.slot_idx == BAND_24G_COUNT + 1);

        int64_t raw_err_us = 0;
        int64_t filtered_err_us = _tsfl_phase_err_us.load(std::memory_order_acquire);

        if (!_tsfl_ref_valid.exchange(true, std::memory_order_acq_rel) || was_trapped) {
            _ref_tsfl.store(hw_tsfl, std::memory_order_release);
            _ref_abs_slot.store(rx_abs_slot, std::memory_order_release);
            if (!_locked.load(std::memory_order_acquire)) {
                filtered_err_us = 0;
                _tsfl_phase_err_us.store(0, std::memory_order_release);
            }
        } else if (!is_band_transition_slot) {
            const uint32_t dt_tsfl_u32 = hw_tsfl - _ref_tsfl.load(std::memory_order_acquire);
            const uint64_t d_slots     = rx_abs_slot - _ref_abs_slot.load(std::memory_order_acquire);
            const int64_t  expected_dt = static_cast<int64_t>(d_slots) * slot_us;

            raw_err_us = static_cast<int64_t>(dt_tsfl_u32) - expected_dt;

            if (raw_err_us > -slot_us / 2 && raw_err_us < slot_us / 2) {
                filtered_err_us = (3 * filtered_err_us + raw_err_us) / 4;
                _tsfl_phase_err_us.store(filtered_err_us, std::memory_order_release);
            }
            _ref_tsfl.store(hw_tsfl, std::memory_order_release);
            _ref_abs_slot.store(rx_abs_slot, std::memory_order_release);
        }

        _last_real_hb_us.store(static_cast<int64_t>(rx_host_us), std::memory_order_release);

        const bool was_locked = _locked.load(std::memory_order_acquire);
        if (!was_locked || was_trapped || !is_band_transition_slot) {
            constexpr int64_t USB_REAP_LATENCY_US = 350;
            _anchor_abs_slot.store(rx_abs_slot, std::memory_order_release);
            _anchor_time_us.store(static_cast<int64_t>(rx_host_us) - USB_REAP_LATENCY_US, std::memory_order_release);
        }
        _locked.store(true, std::memory_order_release);

        _log.WriteEvent(
            "{\"ts_us\":%llu,\"role\":\"rx\",\"event\":\"hb_hit\",\"cycle\":%llu,"
            "\"band\":\"%s\",\"slot\":%u,\"ch\":%u,\"phy\":{\"stbc\":%u,\"sgi\":%u,"
            "\"rssi_a\":%u,\"rssi_b\":%u,\"snr_a\":%d,\"tsfl\":%u,"
            "\"tsfl_raw_err_us\":%lld,\"tsfl_filt_err_us\":%lld}}\n",
            static_cast<unsigned long long>(rx_host_us),
            static_cast<unsigned long long>(hb.cycle_id),
            (hb.band_id == 0) ? "2.4G" : "5.0G",
            hb.slot_idx, hb.ieee_chan,
            pkt.RxAtrib.stbc, pkt.RxAtrib.sgi,
            pkt.RxAtrib.rssi[0], pkt.RxAtrib.rssi[1],
            pkt.RxAtrib.snr[0], hw_tsfl,
            static_cast<long long>(raw_err_us),
            static_cast<long long>(filtered_err_us));
    }

    IRadio &_radio;
    JsonTraceLogger &_log;
    FhssSequenceEngine _engine;
    std::atomic<bool>     _stop{false};
    std::atomic<bool>     _locked{false};
    std::atomic<bool>     _waiting_band_entry{false};
    std::atomic<bool>     _tsfl_ref_valid{false};
    std::atomic<uint32_t> _ref_tsfl{0};
    std::atomic<uint64_t> _ref_abs_slot{0};
    std::atomic<int64_t>  _tsfl_phase_err_us{0};
    std::atomic<int64_t>  _slot_duration_us{20000};
    std::atomic<uint64_t> _anchor_abs_slot{0};
    std::atomic<int64_t>  _anchor_time_us{0};
    std::atomic<int64_t>  _last_real_hb_us{0};
};

static Jaguar1FhssTransceiver *g_xcvr = nullptr;

static void on_signal(int) {
    g_devourer_should_stop = true;
    if (g_xcvr) g_xcvr->Stop();
}

static void usb_event_loop(libusb_context *ctx) {
    while (!g_devourer_should_stop) {
        struct timeval tv{0, 100000};
        libusb_handle_events_timeout_completed(ctx, &tv, nullptr);
    }
}

int main(int argc, char **argv) {
    if (argc < 2 || (std::strcmp(argv[1], "tx") != 0 && std::strcmp(argv[1], "rx") != 0)) {
        std::fprintf(stderr, "Usage: %s <tx|rx> [fichier_trace.jsonl]\n", argv[0]);
        return 1;
    }

    const bool is_tx = (std::strcmp(argv[1], "tx") == 0);
    const char *json_path = (argc >= 3) ? argv[2] : (is_tx ? "trace_tx.jsonl" : "trace_rx.jsonl");

    constexpr uint16_t TARGET_VID = 0x0b05; // ASUS USB-AC56 (RTL8812AU / Jaguar1)
    constexpr uint16_t TARGET_PID = 0x17d2;
    constexpr uint64_t SECRET_K0  = 0x0123456789ABCDEFULL;
    constexpr uint64_t SECRET_K1  = 0xFEDCBA9876543210ULL;

    auto logger = std::make_shared<Logger>();
    devourer::DeviceSession session{logger};

    libusb_context *context = nullptr;
    if (libusb_init(&context) < 0) {
        std::fprintf(stderr, "[ERR] Echec libusb_init\n");
        return 1;
    }
    session.adopt_context(context);

    libusb_device_handle *handle = libusb_open_device_with_vid_pid(context, TARGET_VID, TARGET_PID);
    if (!handle) {
        std::fprintf(stderr, "[ERR] Adaptateur 0b05:17d2 introuvable\n");
        return 1;
    }

    std::shared_ptr<devourer::UsbDeviceLock> usb_lock;
    int rc = devourer::claim_interface_reset_reopen(
        context, handle, logger,
        std::getenv("DEVOURER_SKIP_RESET") == nullptr,
        usb_lock);
    session.adopt_handle(handle);
    if (rc != 0) {
        std::fprintf(stderr, "[ERR] Echec claim_interface_reset_reopen (rc=%d)\n", rc);
        return 1;
    }
    session.adopt_lock(usb_lock);

    devourer::DeviceConfig cfg{};
    cfg.rx.rx_mode                 = devourer::RxMode::Async;
    cfg.rx.urbs                    = 8;
    cfg.tx.retry_limit             = 0;
    cfg.tuning.disable_cca         = is_tx;
    cfg.tuning.disable_iqk         = true;
    cfg.tuning.txpwr_by_rate       = true;
    cfg.tuning.regulation          = devourer::Regulation::ETSI;
    cfg.tuning.teardown_power_down = true;

    WiFiDriver wifi_driver{logger};
    auto owned_device = wifi_driver.CreateRadio(handle, nullptr, usb_lock, cfg);
    if (!owned_device) {
        std::fprintf(stderr, "[ERR] Driver Jaguar1 indisponible dans libdevourer.a\n");
        return 1;
    }
    session.adopt_device(std::move(owned_device));
    IRadio *radio = session.device();

    SelectedChannel init_ch{};
    init_ch.Channel      = 1;
    init_ch.ChannelWidth = CHANNEL_WIDTH_20;
    radio->InitWrite(init_ch);

    std::thread usb_thread(usb_event_loop, context);

    JsonTraceLogger json_log(json_path);
    Jaguar1FhssTransceiver xcvr(*radio, json_log, SECRET_K0, SECRET_K1);
    g_xcvr = &xcvr;
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    if (!xcvr.VerifyHardwareCaps(is_tx ? "tx" : "rx")) {
        std::fprintf(stderr, "[ERR] STBC/SGI non disponible sur cet adaptateur\n");
        g_devourer_should_stop = true;
        if (usb_thread.joinable()) usb_thread.join();
        radio->Stop();
        session.close();
        return 1;
    }

    std::printf("[INFO] Mode %s actif (0b05:17d2, disable_iqk=true) -> traces JSON dans '%s'\n",
                is_tx ? "TX" : "RX", json_path);

    if (is_tx) {
        xcvr.RunTx(std::chrono::milliseconds(20));
    } else {
        xcvr.RunRx(std::chrono::milliseconds(20));
    }

    g_devourer_should_stop = true;
    if (usb_thread.joinable()) usb_thread.join();
    radio->Stop();
    session.close();
    return 0;
}

