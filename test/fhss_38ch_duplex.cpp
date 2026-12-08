/*
g++ -O3 -std=c++20 -Isrc fhss_38ch_duplex.cpp -I../devourer/src/ ../devourer/build/libdevourer.a -lusb-1.0 -lpthread -o fhss_38ch_duplex

./fhss_38ch_duplex --role tx --dwell-ms 20 2>tx_diag.log | tee tx_events.jsonl

./fhss_38ch_duplex --role rx --dwell-ms 20 --hb-ms 80 2>rx_diag.log | tee rx_events.jsonl

*/
// Compilation :
// g++ -O3 -std=c++20 -I../devourer/src fhss_38ch_duplex.cpp ../devourer/build/libdevourer.a -lusb-1.0 -lpthread -o fhss_38ch_duplex
//
// Lancement Host B (Récepteur - démarrer en premier) :
//   sudo ./fhss_38ch_duplex --role rx --dwell-ms 20 --hb-ms 80 2>rx_diag.log | tee rx_events.jsonl
// Lancement Host A (Émetteur) :
//   sudo ./fhss_38ch_duplex --role tx --dwell-ms 20 2>tx_diag.log | tee tx_events.jsonl

#include <libusb-1.0/libusb.h>
#include <atomic>
#include <array>
#include <chrono>
#include <csignal>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "WiFiDriver.h"
#include "IRadio.h"
#include "DeviceConfig.h"
#include "UsbOpen.h"
#include "logger.h"
#include "SelectedChannel.h"
#include "TxMode.h"
#include "TxStats.h"
#include "RxPacket.h"

using namespace std::chrono;

static constexpr uint16_t TARGET_VID = 0x0b05;
static constexpr uint16_t TARGET_PID = 0x17d2;

// Plan de 38 canaux 20 MHz regroupés par bande :
// - Indices 0..12  : 13 canaux 2,4 GHz (sauts intra-bande ~0.3-0.7 ms via FastRetune)
// - Indices 13..37 : 25 canaux 5 GHz   (sauts intra-bande ~0.3-0.7 ms via FastRetune)
// - Transitions 12->13 et 37->0 : bascules inter-bandes (~450 ms avec IQK ou ~140 ms avec --fast-band)
static constexpr std::array<uint8_t, 38> CHANNELS_38 = {
    1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13,
    36, 40, 44, 48, 52, 56, 60, 64,
    100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140,
    149, 153, 157, 161, 165, 169
};

static inline bool is_5ghz(uint8_t ch) { return ch >= 36; }

static std::atomic<bool> g_running{true};
static void on_signal(int) { g_running.store(false, std::memory_order_relaxed); }

static uint64_t now_us() {
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

static std::mutex g_json_mtx;
static void emit_jsonl(const char* fmt, ...) {
    char buf[2048];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n > 0) {
        std::lock_guard<std::mutex> lk(g_json_mtx);
        fwrite(buf, 1, static_cast<size_t>(n), stdout);
        fflush(stdout);
    }
}
enum class FrameType : uint8_t {
    DATA_SYNC = 0x01,
    HEARTBEAT = 0x02
};

#pragma pack(push, 1)
struct FhssPayload {
    uint32_t magic;          // 0x44565238 ("DVR8")
    uint8_t  type;           // FrameType
    uint8_t  slot_idx;       // Index dans CHANNELS_38 (0..37)
    uint8_t  channel;        // Canal attendu
    uint8_t  flags;          // Bit 0: SGI, Bit 1: STBC
    uint32_t seq;            // Numéro de séquence monotone
    uint64_t tx_ts_us;       // Timestamp émission
    int8_t   last_rx_rssi;   // Dernier RSSI mesuré
    int8_t   last_rx_snr;    // Dernier SNR mesuré
    uint16_t rx_ok_count;    // Compteur trames valides reçues
};
#pragma pack(pop)

static std::vector<uint8_t> build_stbc_sgi_packet(uint8_t mcs, const FhssPayload& payload) {
    struct RadiotapHt {
        uint8_t  it_version = 0;
        uint8_t  it_pad = 0;
        uint16_t it_len = 12;
        uint32_t it_present = (1u << 19); // IEEE80211_RADIOTAP_MCS
        uint8_t  mcs_known = 0x01 | 0x02 | 0x04 | 0x20; // BW | MCS | GI | STBC
        uint8_t  mcs_flags = 0x00 | 0x04 | (1u << 5);   // 20MHz | SGI | STBC 1 stream
        uint8_t  mcs_index = 3;
        uint8_t  pad = 0;
    } __attribute__((packed));

    RadiotapHt rtap;
    rtap.mcs_index = mcs;

    uint8_t dot11[24] = {
        0x08, 0x00,                         // Frame Control: Data
        0x00, 0x00,                         // Duration
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, // Addr1 (DA: Broadcast)
        0x57, 0x42, 0x75, 0x05, 0xd6, 0x00, // Addr2 (SA canonique Devourer)
        0x57, 0x42, 0x75, 0x05, 0xd6, 0x00, // Addr3 (BSSID)
        0x00, 0x00                          // Sequence Control
    };
    uint16_t seq_ctrl = static_cast<uint16_t>((payload.seq & 0x0FFF) << 4);
    dot11[22] = seq_ctrl & 0xFF;
    dot11[23] = (seq_ctrl >> 8) & 0xFF;

    std::vector<uint8_t> pkt(sizeof(rtap) + sizeof(dot11) + sizeof(FhssPayload));
    std::memcpy(pkt.data(), &rtap, sizeof(rtap));
    std::memcpy(pkt.data() + sizeof(rtap), dot11, sizeof(dot11));
    std::memcpy(pkt.data() + sizeof(rtap) + sizeof(dot11), &payload, sizeof(FhssPayload));
    return pkt;
}

struct ChannelStats {
    std::atomic<uint64_t> tx_sent{0};
    std::atomic<uint64_t> rx_ok{0};
    std::atomic<uint64_t> rx_bad_crc{0};
    std::atomic<uint64_t> stbc_sgi_verified{0};
    std::atomic<int64_t>  rssi_sum{0};
    std::atomic<int64_t>  snr_sum{0};
    std::atomic<uint64_t> last_switch_us{0};
};

struct UsbRadioGuard {
    libusb_context* ctx = nullptr;
    libusb_device_handle* handle = nullptr;
    int iface = 0;
    std::shared_ptr<devourer::UsbDeviceLock> usb_lock;
    std::unique_ptr<IRadio> radio;

    ~UsbRadioGuard() {
        if (radio) {
            radio->Stop();
            radio.reset();
        }
        usb_lock.reset();
        if (handle) {
            libusb_release_interface(handle, iface);
            libusb_close(handle);
        }
        if (ctx) {
            libusb_exit(ctx);
        }
    }
};
int main(int argc, char** argv) {
    std::string role = "tx";
    uint32_t dwell_ms = 20;
    uint32_t hb_period_ms = 80;
    uint8_t mcs_idx = 3;
    bool fast_band = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--role" && i + 1 < argc) role = argv[++i];
        else if (arg == "--dwell-ms" && i + 1 < argc) dwell_ms = std::stoul(argv[++i]);
        else if (arg == "--hb-ms" && i + 1 < argc) hb_period_ms = std::stoul(argv[++i]);
        else if (arg == "--mcs" && i + 1 < argc) mcs_idx = static_cast<uint8_t>(std::stoul(argv[++i]));
        else if (arg == "--fast-band") fast_band = true;
    }

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    const uint64_t t0_us = now_us();
    UsbRadioGuard guard;

    if (libusb_init(&guard.ctx) < 0) {
        fprintf(stderr, "devourer [E] Echec libusb_init\n");
        return 1;
    }

    guard.handle = libusb_open_device_with_vid_pid(guard.ctx, TARGET_VID, TARGET_PID);
    if (!guard.handle) {
        fprintf(stderr, "devourer [E] Adaptateur 0b05:17d2 (ASUS USB-AC56) introuvable\n");
        return 1;
    }

    Logger_t logger = std::make_shared<Logger>();

    guard.iface = devourer::find_wifi_interface(guard.handle);
    int rc = devourer::claim_interface_then_reset(
        guard.handle, guard.iface, logger, /*do_reset=*/true, guard.usb_lock);
    if (rc != 0) {
        fprintf(stderr, "devourer [E] claim_interface_then_reset a echoue (rc=%d)\n", rc);
        return 1;
    }

    devourer::DeviceConfig cfg;
    cfg.rx.keep_corrupted = false;
    if (fast_band) {
        cfg.tuning.disable_iqk = true; // Évite les ~300 ms d'IQK à chaque bascule de bande
    }

    WiFiDriver driver(logger);
    guard.radio = driver.CreateRadio(guard.handle, guard.ctx, guard.usb_lock, cfg);
    if (!guard.radio) {
        fprintf(stderr, "devourer [E] CreateRadio a echoue sur 0b05:17d2\n");
        return 1;
    }

    SelectedChannel init_ch{};
    init_ch.Channel = CHANNELS_38[0];
    init_ch.ChannelOffset = 0;
    init_ch.ChannelWidth = CHANNEL_WIDTH_20;
    guard.radio->InitWrite(init_ch);

    guard.radio->SetCcaMode(true);

    devourer::TxMode tx_mode{};
    tx_mode.mode = devourer::TxMode::Mode::HT;
    tx_mode.ht_mcs = mcs_idx;
    tx_mode.bw_mhz = 20;
    tx_mode.sgi = true;
    tx_mode.stbc = true;
    guard.radio->SetTxMode(tx_mode);

    std::array<ChannelStats, 38> ch_stats;
    std::atomic<uint8_t> current_slot{0};
    std::atomic<int8_t>  latest_rssi{-100};
    std::atomic<int8_t>  latest_snr{0};
    std::atomic<uint64_t> total_rx_frames{0};
    std::atomic<uint64_t> total_hb_rx{0};
    std::atomic<uint64_t> last_hb_seen_us{now_us()};
    auto rx_callback = [&](const Packet& pkt) {
        if (pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX) {
            return;
        }

        uint8_t slot = current_slot.load(std::memory_order_acquire);
        uint8_t ch = CHANNELS_38[slot];

        if (pkt.RxAtrib.crc_err) {
            ch_stats[slot].rx_bad_crc.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        int rssi = pkt.RxAtrib.rssi[0];
        int snr  = pkt.RxAtrib.snr[0];
        if (pkt.RxAtrib.physt) {
            latest_rssi.store(static_cast<int8_t>(rssi), std::memory_order_relaxed);
            latest_snr.store(static_cast<int8_t>(snr), std::memory_order_relaxed);
            ch_stats[slot].rssi_sum.fetch_add(rssi, std::memory_order_relaxed);
            ch_stats[slot].snr_sum.fetch_add(snr, std::memory_order_relaxed);
        }

        ch_stats[slot].rx_ok.fetch_add(1, std::memory_order_relaxed);
        total_rx_frames.fetch_add(1, std::memory_order_relaxed);

        if (pkt.RxAtrib.physt && pkt.RxAtrib.stbc > 0 && pkt.RxAtrib.sgi > 0 &&
            pkt.RxAtrib.bw == CHANNEL_WIDTH_20) {
            ch_stats[slot].stbc_sgi_verified.fetch_add(1, std::memory_order_relaxed);
        }

        size_t fcs_len = pkt.RxAtrib.fcs_present ? 4 : 0;
        if (pkt.Data.size() >= 24 + sizeof(FhssPayload) + fcs_len) {
            const auto* pl = reinterpret_cast<const FhssPayload*>(pkt.Data.data() + 24);
            if (pl->magic == 0x44565238) {
                if (pl->type == static_cast<uint8_t>(FrameType::DATA_SYNC)) {
                    if (role == "rx" && pl->slot_idx < CHANNELS_38.size() && pl->slot_idx != slot) {
                        current_slot.store(pl->slot_idx, std::memory_order_release);
                    }
                    emit_jsonl("{\"ev\":\"rx.frame\",\"t_ms\":%llu,\"tsfl\":%u,\"ch\":%u,\"slot\":%u,"
                               "\"seq\":%u,\"rssi\":[%u,%u],\"snr\":[%d,%d],\"evm\":[%d,%d],"
                               "\"cfo_khz\":%.1f,\"bw\":%u,\"stbc\":%u,\"sgi\":%u}\n",
                               (now_us() - t0_us) / 1000ULL, pkt.RxAtrib.tsfl, ch, slot, pl->seq,
                               pkt.RxAtrib.rssi[0], pkt.RxAtrib.rssi[1],
                               pkt.RxAtrib.snr[0], pkt.RxAtrib.snr[1],
                               pkt.RxAtrib.evm[0], pkt.RxAtrib.evm[1],
                               pkt.RxAtrib.cfo_tail * 2.5,
                               pkt.RxAtrib.bw, pkt.RxAtrib.stbc, pkt.RxAtrib.sgi);
                } else if (pl->type == static_cast<uint8_t>(FrameType::HEARTBEAT)) {
                    total_hb_rx.fetch_add(1, std::memory_order_relaxed);
                    last_hb_seen_us.store(now_us(), std::memory_order_relaxed);
                    emit_jsonl("{\"ev\":\"heartbeat.rx\",\"t_ms\":%llu,\"tsfl\":%u,\"ch\":%u,\"seq\":%u,"
                               "\"peer_rssi\":%d,\"peer_snr\":%d,\"peer_rx_ok\":%u,\"local_rssi\":%d}\n",
                               (now_us() - t0_us) / 1000ULL, pkt.RxAtrib.tsfl, ch, pl->seq,
                               pl->last_rx_rssi, pl->last_rx_snr, pl->rx_ok_count, rssi);
                }
            }
        }
    };

    std::atomic<bool> rx_loop_started{false};
    std::thread rx_thread([&]() {
        if (!g_running.load(std::memory_order_acquire)) {
            return;
        }
        rx_loop_started.store(true, std::memory_order_release);
        guard.radio->StartRxLoop(rx_callback);
    });

    while (g_running.load(std::memory_order_acquire) &&
           !rx_loop_started.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(milliseconds(1));
    }

    uint32_t tx_seq = 0;
    uint32_t hb_seq = 0;
    uint64_t last_hb_tx_us = now_us();
    uint64_t last_summary_us = now_us();
    uint8_t prev_ch = CHANNELS_38[0];
    bool hold_for_sync = false;

    fprintf(stderr, "devourer [I] Demarrage FHSS 38 canaux (2.4+5GHz) | role=%s | MCS%u/20/SGI/STBC\n",
            role.c_str(), mcs_idx);
    while (g_running.load(std::memory_order_relaxed)) {
        uint8_t slot = current_slot.load(std::memory_order_acquire);
        uint8_t target_ch = CHANNELS_38[slot];
        bool band_changed = (is_5ghz(target_ch) != is_5ghz(prev_ch));

        uint64_t t_sw0 = now_us();
        guard.radio->FastRetune(target_ch, /*cache_rf=*/true);
        uint64_t switch_us = now_us() - t_sw0;
        ch_stats[slot].last_switch_us.store(switch_us, std::memory_order_relaxed);

        if (band_changed) {
            std::this_thread::sleep_for(milliseconds(2));
            if (role == "rx") {
                hold_for_sync = true; // Attendre la fin de calibration IQK du TX avant de reprendre
            }
        }

        emit_jsonl("{\"ev\":\"hop.dwell\",\"t_ms\":%llu,\"role\":\"%s\",\"slot\":%u,"
                   "\"ch\":%u,\"band\":\"%s\",\"band_switch\":%d,\"switch_us\":%llu}\n",
                   (now_us() - t0_us) / 1000ULL, role.c_str(), slot, target_ch,
                   is_5ghz(target_ch) ? "5G" : "2G4", band_changed ? 1 : 0, switch_us);

        uint64_t dwell_end_us = now_us() + (dwell_ms * 1000ULL);

        if (role == "tx") {
            while (g_running.load() && now_us() < dwell_end_us) {
                FhssPayload pl{};
                pl.magic    = 0x44565238;
                pl.type     = static_cast<uint8_t>(FrameType::DATA_SYNC);
                pl.slot_idx = slot;
                pl.channel  = target_ch;
                pl.flags    = 0x03;
                pl.seq      = ++tx_seq;
                pl.tx_ts_us = now_us();

                auto pkt = build_stbc_sgi_packet(mcs_idx, pl);
                if (guard.radio->send_packet(pkt.data(), pkt.size())) {
                    ch_stats[slot].tx_sent.fetch_add(1, std::memory_order_relaxed);
                }
                std::this_thread::sleep_for(microseconds(1500));
            }

            uint64_t hb_age_ms = (now_us() - last_hb_seen_us.load()) / 1000ULL;
            if (hb_age_ms > 1500) {
                emit_jsonl("{\"ev\":\"heartbeat.timeout\",\"t_ms\":%llu,\"age_ms\":%llu}\n",
                           (now_us() - t0_us) / 1000ULL, hb_age_ms);
            }
        } else {
            // Attente de la première balise DATA_SYNC du TX après un changement de bande
            if (hold_for_sync) {
                uint64_t sync_deadline_us = now_us() + 250000ULL;
                uint64_t rx_before = total_rx_frames.load(std::memory_order_relaxed);
                while (g_running.load() && now_us() < sync_deadline_us) {
                    if (total_rx_frames.load(std::memory_order_relaxed) > rx_before) {
                        dwell_end_us = now_us() + (dwell_ms * 1000ULL);
                        break;
                    }
                    std::this_thread::sleep_for(microseconds(500));
                }
                hold_for_sync = false;
            }

            uint64_t listen_until_us = (dwell_end_us > 3000) ? (dwell_end_us - 3000) : dwell_end_us;
            while (g_running.load() && now_us() < listen_until_us) {
                std::this_thread::sleep_for(microseconds(500));
            }

            if ((now_us() - last_hb_tx_us) >= (hb_period_ms * 1000ULL)) {
                FhssPayload hb{};
                hb.magic        = 0x44565238;
                hb.type         = static_cast<uint8_t>(FrameType::HEARTBEAT);
                hb.slot_idx     = slot;
                hb.channel      = target_ch;
                hb.flags        = 0x03;
                hb.seq          = ++hb_seq;
                hb.tx_ts_us     = now_us();
                hb.last_rx_rssi = latest_rssi.load();
                hb.last_rx_snr  = latest_snr.load();
                hb.rx_ok_count  = static_cast<uint16_t>(total_rx_frames.load() & 0xFFFF);

                auto pkt = build_stbc_sgi_packet(mcs_idx, hb);
                guard.radio->send_packet(pkt.data(), pkt.size());
                last_hb_tx_us = now_us();
                emit_jsonl("{\"ev\":\"heartbeat.tx\",\"t_ms\":%llu,\"ch\":%u,\"seq\":%u,\"rssi\":%d}\n",
                           (now_us() - t0_us) / 1000ULL, target_ch, hb.seq, hb.last_rx_rssi);
            }
        }

        if ((now_us() - last_summary_us) >= 2000000ULL) {
            uint64_t total_tx = 0, total_stbc_sgi = 0;
            for (const auto& st : ch_stats) {
                total_tx += st.tx_sent.load();
                total_stbc_sgi += st.stbc_sgi_verified.load();
            }
            auto tx_s = guard.radio->GetTxStats();
            auto rx_q = guard.radio->GetRxQuality();
            emit_jsonl("{\"ev\":\"stats.summary\",\"t_ms\":%llu,\"role\":\"%s\","
                       "\"tx_total\":%llu,\"usb_sub\":%llu,\"usb_fail\":%llu,"
                       "\"usb_inflight\":%u,\"usb_timeout\":%d,\"usb_rc\":%d,"
                       "\"rx_ok\":%llu,\"stbc_sgi_ok\":%llu,\"hb_rx\":%llu,\"noise_floor_dbm\":%.1f}\n",
                       (now_us() - t0_us) / 1000ULL, role.c_str(),
                       total_tx, tx_s.submitted, tx_s.failed,
                       tx_s.inflight, tx_s.last_was_timeout ? 1 : 0, tx_s.last_error_rc,
                       total_rx_frames.load(), total_stbc_sgi, total_hb_rx.load(),
                       rx_q.noise_floor_dbm);
            last_summary_us = now_us();
        }

        prev_ch = target_ch;
        uint8_t next_slot = static_cast<uint8_t>((current_slot.load() + 1) % CHANNELS_38.size());
        current_slot.store(next_slot, std::memory_order_release);
    }

    fprintf(stderr, "devourer [I] Arret propre et vidange des URBs USB...\n");
    guard.radio->StopRxLoop();
    if (rx_thread.joinable()) rx_thread.join();

    for (size_t i = 0; i < CHANNELS_38.size(); ++i) {
        uint64_t rx = ch_stats[i].rx_ok.load();
        double mean_rssi = rx ? (static_cast<double>(ch_stats[i].rssi_sum.load()) / rx) : -128.0;
        double mean_snr  = rx ? (static_cast<double>(ch_stats[i].snr_sum.load()) / rx) : 0.0;
        emit_jsonl("{\"ev\":\"stats.channel\",\"slot\":%zu,\"ch\":%u,\"tx\":%llu,"
                   "\"rx_ok\":%llu,\"stbc_sgi_ok\":%llu,\"mean_rssi\":%.1f,\"mean_snr\":%.1f,\"last_switch_us\":%llu}\n",
                   i, CHANNELS_38[i], ch_stats[i].tx_sent.load(), rx,
                   ch_stats[i].stbc_sgi_verified.load(), mean_rssi, mean_snr,
                   ch_stats[i].last_switch_us.load());
    }

    return 0;
}

