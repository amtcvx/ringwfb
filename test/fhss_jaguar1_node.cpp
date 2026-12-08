/*
g++ -std=c++20 -O2 fhss_jaguar1_node.cpp -I../devourer/src -L../devourer/build -ldevourer $(pkg-config --cflags --libs libusb-1.0) -lpthread -o fhss_jaguar1_node

./fhss_jaguar1_node 0x20260B0517D2 90 tx

./fhss_jaguar1_node 0x20260B0517D2 90 rx

*/
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <libusb-1.0/libusb.h>

#include "DeviceConfig.h"
#include "IRadio.h"
#include "logger.h"
#include "RxPacket.h"
#include "SelectedChannel.h"
#include "WiFiDriver.h"

namespace {

constexpr uint16_t TARGET_VID = 0x0b05; // ASUS
constexpr uint16_t TARGET_PID = 0x17d2; // USB-AC56 (RTL8812AU - jaguar1)

// 13 canaux 2,4 GHz + 25 canaux 5 GHz (incluant le canal 144) = 38 canaux valides
constexpr std::array<uint8_t, 13> CHANNELS_2G = {
    1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13
};

constexpr std::array<uint8_t, 25> CHANNELS_5G = {
    36, 40, 44, 48, 52, 56, 60, 64,
    100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
    149, 153, 157, 161, 165
};

// Durée allouée uniquement lors d'une bascule inter-bande (2.4G <-> 5G, mesurée jusqu'à ~480 ms)
constexpr uint32_t INTER_BAND_DWELL_MS = 580;

constexpr std::array<uint8_t, 4> HB_MAGIC = {'O', 'I', 'P', 'C'};
constexpr uint8_t HB_VERSION = 1;

#pragma pack(push, 1)
struct HeartbeatPayload {
    std::array<uint8_t, 4> magic;
    uint8_t version;
    uint8_t current_hop_idx;
    uint32_t seq_num;
    uint32_t tx_tsf_low_us;
    int8_t reported_rssi;
    int8_t reported_snr;
    int8_t thermal_delta;
};

struct RadiotapTxStbcSgi {
    uint8_t it_version = 0;
    uint8_t it_pad = 0;
    uint16_t it_len = sizeof(RadiotapTxStbcSgi);
    uint32_t it_present = (1u << 19); // IEEE80211_RADIOTAP_MCS
    uint8_t mcs_known = 0x01 | 0x02 | 0x04 | 0x20; // BW | MCS | GI | STBC
    uint8_t mcs_flags = 0x00 | 0x04 | (1u << 5);   // 20 MHz | SGI (400 ns) | STBC 1-stream
    uint8_t mcs_index = 2;                         // HT MCS2 (QPSK 3/4)
};

struct Ieee80211Hdr {
    uint16_t frame_control = 0x0008; // Data
    uint16_t duration = 0;
    std::array<uint8_t, 6> addr1 = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    std::array<uint8_t, 6> addr2 = {0x57, 0x42, 0x75, 0x05, 0xD6, 0x01};
    std::array<uint8_t, 6> addr3 = {0x57, 0x42, 0x75, 0x05, 0xD6, 0x00};
    uint16_t seq_ctrl = 0;
};
#pragma pack(pop)

struct ChannelStats {
    uint64_t rx_packets = 0;
    uint64_t rx_corrupted = 0;
    uint64_t missed_seq = 0;
    uint32_t last_seq = 0;
    bool has_seq = false;
    int64_t rssi_sum = 0;
    int64_t snr_sum = 0;
    bool blacklisted = false;

    double avg_rssi() const {
        return rx_packets > 0 ? static_cast<double>(rssi_sum) / rx_packets : -100.0;
    }
    double avg_snr() const {
        return rx_packets > 0 ? static_cast<double>(snr_sum) / rx_packets : 0.0;
    }
    double per() const {
        uint64_t total = rx_packets + missed_seq + rx_corrupted;
        return total > 0 ? static_cast<double>(missed_seq + rx_corrupted) / total : 0.0;
    }
};

std::atomic<bool> g_running{true};

void signal_handler(int) {
    g_running.store(false, std::memory_order_relaxed);
}

bool is_5ghz(uint8_t ch) {
    return ch >= 36;
}

std::array<uint8_t, 38> build_band_grouped_sequence(uint64_t seed) {
    std::array<uint8_t, 13> pool_2g = CHANNELS_2G;
    std::array<uint8_t, 25> pool_5g = CHANNELS_5G;

    std::mt19937_64 rng(seed);
    std::shuffle(pool_2g.begin(), pool_2g.end(), rng);
    std::shuffle(pool_5g.begin(), pool_5g.end(), rng);

    std::array<uint8_t, 38> seq{};
    size_t out = 0, i5 = 0, i2 = 0;

    constexpr std::array<size_t, 3> blocks_5g = {9, 8, 8}; // Total = 25
    constexpr std::array<size_t, 3> blocks_2g = {5, 4, 4}; // Total = 13

    for (size_t b = 0; b < 3; ++b) {
        for (size_t k = 0; k < blocks_5g[b] && i5 < pool_5g.size(); ++k) {
            seq[out++] = pool_5g[i5++];
        }
        for (size_t k = 0; k < blocks_2g[b] && i2 < pool_2g.size(); ++k) {
            seq[out++] = pool_2g[i2++];
        }
    }
    return seq;
}

} // namespace
int main(int argc, char* argv[]) {
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    // Défaut recommandé : intra_dwell_ms = 90 ms (double Heartbeat à 52 ms et 64 ms)
    uint64_t hop_seed = (argc > 1) ? std::stoull(argv[1], nullptr, 0) : 0x20260B0517D2ULL;
    uint32_t intra_dwell_ms = (argc > 2) ? static_cast<uint32_t>(std::stoul(argv[2])) : 90;
    bool master_tx_mode = (argc > 3 && std::string(argv[3]) == "tx");

    auto hop_sequence = build_band_grouped_sequence(hop_seed);

    libusb_context* usb_ctx = nullptr;
    if (libusb_init(&usb_ctx) < 0) {
        std::cerr << "[ERREUR] Échec de libusb_init.\n";
        return 1;
    }

    libusb_device_handle* handle = libusb_open_device_with_vid_pid(usb_ctx, TARGET_VID, TARGET_PID);
    if (!handle) {
        std::cerr << "[ERREUR] Périphérique 0b05:17d2 introuvable.\n";
        libusb_exit(usb_ctx);
        return 1;
    }

    if (libusb_kernel_driver_active(handle, 0) == 1) {
        libusb_detach_kernel_driver(handle, 0);
    }
    if (libusb_claim_interface(handle, 0) < 0) {
        std::cerr << "[ERREUR] Impossible de réclamer l'interface USB 0.\n";
        libusb_close(handle);
        libusb_exit(usb_ctx);
        return 1;
    }

    auto logger = std::make_shared<Logger>();
    logger->set_level(Logger::Level::Warn);

    devourer::DeviceConfig cfg;
    cfg.rx.keep_corrupted = true;
    cfg.rx.urbs = 4;
    cfg.rx.urb_bytes = 4096;
    cfg.tuning.disable_cca = true;

    WiFiDriver driver(logger);
    auto radio = driver.CreateRadio(handle, usb_ctx, nullptr, cfg);
    if (!radio) {
        std::cerr << "[ERREUR] CreateRadio() a échoué pour 0b05:17d2.\n";
        libusb_release_interface(handle, 0);
        libusb_close(handle);
        libusb_exit(usb_ctx);
        return 1;
    }

    auto tx_caps = radio->GetTxCaps();
    auto adapter_caps = radio->GetAdapterCaps();
    std::cout << "Radio détectée : " << adapter_caps.chip_name
              << " | STBC_OK=" << tx_caps.stbc_ok << "\n";

    auto t0_epoch = std::chrono::steady_clock::now();
    auto now_us = [&]() -> uint64_t {
        return std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - t0_epoch).count();
    };

    std::ofstream trace_file("sync_trace.csv", std::ios::out | std::ios::trunc);
    std::mutex trace_mtx;
    if (trace_file.is_open()) {
        trace_file << "timestamp_us,event,state,hop_idx,channel,band,dwell_ms,retune_us,phase_err_us,tsf_delta_us,rssi_dbm,snr_db,seq_num\n";
    }

    std::mutex stats_mtx;
    std::array<ChannelStats, 38> channel_stats{};
    std::atomic<uint8_t> current_hop_idx{0};
    std::atomic<uint64_t> heartbeat_rx_count{0};
    std::atomic<int32_t> last_tsf_delta_us{0};
    std::atomic<int8_t> last_rx_rssi{-100};
    std::atomic<int8_t> last_rx_snr{0};
    std::atomic<int8_t> cached_thermal_delta{0};

    std::atomic<bool> is_locked{master_tx_mode};
    std::atomic<bool> force_wakeup_now{false};
    std::atomic<uint64_t> last_slot_start_us{now_us()};
    std::atomic<uint32_t> active_slot_dwell_ms{intra_dwell_ms};
    std::atomic<int64_t> phase_correction_us{0};

    uint8_t active_channel = hop_sequence[0];
    SelectedChannel init_ch{};
    init_ch.Channel = active_channel;
    init_ch.ChannelOffset = 0;
    init_ch.ChannelWidth = CHANNEL_WIDTH_20;

    radio->InitWrite(init_ch);
    radio->SetCcaMode(true);

    // 3. Callback RX : verrouillage synchro immédiat à l'acquisition + suivi de phase filtré
    auto rx_callback = [&](const Packet& pkt) {
        uint64_t rx_arrival_us = now_us();
        uint8_t idx = current_hop_idx.load(std::memory_order_relaxed);

        int8_t rssi_dbm = static_cast<int8_t>(pkt.RxAtrib.rssi[0]) - 100;
        int8_t snr_db = pkt.RxAtrib.snr[0];

        {
            std::lock_guard<std::mutex> lock(stats_mtx);
            auto& st = channel_stats[idx];
            if (pkt.RxAtrib.crc_err) {
                st.rx_corrupted++;
                return;
            }
            st.rx_packets++;
            st.rssi_sum += rssi_dbm;
            st.snr_sum += snr_db;
        }

        last_rx_rssi.store(rssi_dbm, std::memory_order_relaxed);
        last_rx_snr.store(snr_db, std::memory_order_relaxed);

        const size_t min_len = sizeof(Ieee80211Hdr) + sizeof(HeartbeatPayload);
        if (pkt.Data.size() >= min_len) {
            const auto* hb = reinterpret_cast<const HeartbeatPayload*>(
                pkt.Data.data() + sizeof(Ieee80211Hdr));

            if (hb->magic == HB_MAGIC && hb->version == HB_VERSION) {
                heartbeat_rx_count.fetch_add(1, std::memory_order_relaxed);

                uint8_t remote_idx = hb->current_hop_idx;
                uint8_t local_idx = current_hop_idx.load(std::memory_order_relaxed);
                bool was_locked = is_locked.load(std::memory_order_relaxed);

                // Acquisition initiale (SEARCH -> LOCKED)
                if (!master_tx_mode && !was_locked && remote_idx < 38) {
                    current_hop_idx.store(remote_idx, std::memory_order_relaxed);
                    is_locked.store(true, std::memory_order_relaxed);
                    last_slot_start_us.store(rx_arrival_us - 58000ULL, std::memory_order_relaxed);
                    phase_correction_us.store(0, std::memory_order_relaxed);
                    force_wakeup_now.store(true, std::memory_order_relaxed);
                } else if (remote_idx < 38 && (remote_idx >= local_idx || (local_idx > 30 && remote_idx < 5))) {
                    current_hop_idx.store(remote_idx, std::memory_order_relaxed);
                }

                uint64_t slot_t0 = last_slot_start_us.load(std::memory_order_relaxed);
                uint32_t slot_dwell = active_slot_dwell_ms.load(std::memory_order_relaxed);
                int64_t arrival_offset_us = static_cast<int64_t>(rx_arrival_us) - static_cast<int64_t>(slot_t0);

                // Centre des deux Heartbeats : 58 ms (intra-bande) ou 502 ms (inter-bande)
                int64_t target_offset_us = (slot_dwell == INTER_BAND_DWELL_MS)
                    ? 502000LL
                    : 58000LL;
                int64_t phase_err = was_locked ? (arrival_offset_us - target_offset_us) : 0;

                // Correction douce bornée à ±10 ms si le paquet correspond au slot actif
                if (!master_tx_mode && was_locked && remote_idx == local_idx && std::abs(phase_err) < 8000) {
                    int64_t step = std::clamp<int64_t>(phase_err / 2, -10000, 10000);
                    phase_correction_us.store(step, std::memory_order_relaxed);
                }

                int32_t tsf_delta = 0;
                if (pkt.RxAtrib.tsfl != 0 && hb->tx_tsf_low_us != 0) {
                    tsf_delta = static_cast<int32_t>(pkt.RxAtrib.tsfl - hb->tx_tsf_low_us);
                    last_tsf_delta_us.store(tsf_delta, std::memory_order_relaxed);
                }

                {
                    std::lock_guard<std::mutex> lock(stats_mtx);
                    auto& st = channel_stats[remote_idx < 38 ? remote_idx : idx];
                    if (st.has_seq && hb->seq_num > st.last_seq + 1) {
                        st.missed_seq += (hb->seq_num - st.last_seq - 1);
                    }
                    st.last_seq = hb->seq_num;
                    st.has_seq = true;
                }

                if (trace_file.is_open()) {
                    uint8_t ch = hop_sequence[remote_idx < 38 ? remote_idx : idx];
                    std::lock_guard<std::mutex> tlock(trace_mtx);
                    trace_file << rx_arrival_us << ",HB_RX,"
                               << (is_locked.load() ? "LOCKED" : "SEARCH") << ","
                               << int(remote_idx) << "," << int(ch) << ","
                               << (is_5ghz(ch) ? "5G" : "2.4G") << ","
                               << slot_dwell << ",0,"
                               << phase_err << "," << tsf_delta << ","
                               << int(rssi_dbm) << "," << int(snr_db) << ","
                               << hb->seq_num << "\n";
                }
            }
        }
    };

    std::thread rx_thread([&]() {
        radio->StartRxLoop(rx_callback);
    });
    std::atomic<uint32_t> missed_hops{0};
    std::atomic<uint64_t> last_retune_duration_us{0};

    // 4. Thread de statistiques & blacklistage adaptatif AFH
    std::thread stats_thread([&]() {
        while (g_running.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::seconds(2));
            if (!g_running.load(std::memory_order_relaxed)) break;

            uint32_t blacklisted_cnt = 0;
            {
                std::lock_guard<std::mutex> lock(stats_mtx);
                for (size_t i = 0; i < 38; ++i) {
                    uint64_t obs = channel_stats[i].rx_packets +
                                   channel_stats[i].missed_seq +
                                   channel_stats[i].rx_corrupted;
                    if (obs >= 100 && channel_stats[i].per() > 0.85) {
                        channel_stats[i].blacklisted = true;
                    }
                    if (channel_stats[i].blacklisted) {
                        blacklisted_cnt++;
                    }
                }
            }

            if (trace_file.is_open()) {
                std::lock_guard<std::mutex> tlock(trace_mtx);
                trace_file.flush();
            }

            uint8_t idx = current_hop_idx.load(std::memory_order_relaxed);
            uint8_t ch = hop_sequence[idx];
            std::cout << "\r[" << (is_locked.load() ? "LOCKED" : "SEARCH") << "]"
                      << " Ch:" << std::setw(3) << int(ch)
                      << " (" << (is_5ghz(ch) ? "5G  " : "2.4G") << ")"
                      << " | Dwell:" << std::setw(3) << active_slot_dwell_ms.load() << "ms"
                      << " | Retune:" << std::setw(6) << last_retune_duration_us.load() << "us"
                      << " | HB_RX:" << std::setw(5) << heartbeat_rx_count.load()
                      << " | RSSI:" << std::setw(4) << int(last_rx_rssi.load()) << "dBm"
                      << " | Excl:" << blacklisted_cnt << "/38   " << std::flush;
        }
    });

    // 5. Boucle principale : FHSS regroupé par bande + double Heartbeat intra et inter-bande
    std::array<uint8_t, sizeof(RadiotapTxStbcSgi) + sizeof(Ieee80211Hdr) + sizeof(HeartbeatPayload)> tx_frame{};
    auto* rtap = reinterpret_cast<RadiotapTxStbcSgi*>(tx_frame.data());
    auto* dot11 = reinterpret_cast<Ieee80211Hdr*>(tx_frame.data() + sizeof(RadiotapTxStbcSgi));
    auto* hb = reinterpret_cast<HeartbeatPayload*>(
        tx_frame.data() + sizeof(RadiotapTxStbcSgi) + sizeof(Ieee80211Hdr));

    *rtap = RadiotapTxStbcSgi{};
    *dot11 = Ieee80211Hdr{};
    hb->magic = HB_MAGIC;
    hb->version = HB_VERSION;

    uint32_t tx_seq = 0;
    uint64_t last_hb_seen = 0;
    std::cout << "Liaison FHSS par bande active | Mode=" << (master_tx_mode ? "MAITRE_TX" : "AUTO_SYNC")
              << " | IntraDwell=" << intra_dwell_ms << "ms | InterDwell=" << INTER_BAND_DWELL_MS << "ms\n";

    while (g_running.load(std::memory_order_relaxed)) {
        auto slot_start = std::chrono::steady_clock::now();
        uint64_t slot_start_us = now_us();
        last_slot_start_us.store(slot_start_us, std::memory_order_relaxed);

        uint64_t current_hb = heartbeat_rx_count.load(std::memory_order_relaxed);
        if (current_hb > last_hb_seen) {
            last_hb_seen = current_hb;
            missed_hops.store(0, std::memory_order_relaxed);
            if (!is_locked.load(std::memory_order_relaxed)) {
                is_locked.store(true, std::memory_order_relaxed);
            }
        } else if (!master_tx_mode && is_locked.load(std::memory_order_relaxed)) {
            uint32_t missed = missed_hops.fetch_add(1, std::memory_order_relaxed) + 1;
            if (missed >= 38) {
                is_locked.store(false, std::memory_order_relaxed);
                current_hop_idx.store(0, std::memory_order_relaxed);
            }
        }

        uint8_t next_idx = current_hop_idx.load(std::memory_order_relaxed);
        if (is_locked.load(std::memory_order_relaxed)) {
            next_idx = (next_idx + 1) % 38;
            std::lock_guard<std::mutex> lock(stats_mtx);
            for (int attempt = 0; attempt < 38; ++attempt) {
                if (!channel_stats[next_idx].blacklisted) break;
                next_idx = (next_idx + 1) % 38;
            }
            current_hop_idx.store(next_idx, std::memory_order_relaxed);
        }

        uint8_t target_ch = hop_sequence[next_idx];
        bool band_changed = (is_5ghz(target_ch) != is_5ghz(active_channel));
        uint32_t current_dwell = band_changed ? INTER_BAND_DWELL_MS : intra_dwell_ms;
        active_slot_dwell_ms.store(current_dwell, std::memory_order_relaxed);

        uint64_t retune_us = 0;
        if (target_ch != active_channel) {
            uint64_t t_before = now_us();
            radio->FastRetune(target_ch, true);
            retune_us = now_us() - t_before;
            last_retune_duration_us.store(retune_us, std::memory_order_relaxed);
            active_channel = target_ch;
        }

        if (trace_file.is_open()) {
            std::lock_guard<std::mutex> tlock(trace_mtx);
            trace_file << slot_start_us << ",HOP,"
                       << (is_locked.load() ? "LOCKED" : "SEARCH") << ","
                       << int(next_idx) << "," << int(target_ch) << ","
                       << (is_5ghz(target_ch) ? "5G" : "2.4G") << ","
                       << current_dwell << "," << retune_us << ",0,"
                       << last_tsf_delta_us.load() << ","
                       << int(last_rx_rssi.load()) << ","
                       << int(last_rx_snr.load()) << ","
                       << tx_seq << "\n";
        }

        auto send_heartbeat = [&]() {
            uint32_t now_tsf_low = 0;
            try {
                now_tsf_low = static_cast<uint32_t>(radio->ReadTsf() & 0xFFFFFFFFULL);
            } catch (...) {}

            hb->current_hop_idx = next_idx;
            hb->seq_num = ++tx_seq;
            hb->tx_tsf_low_us = now_tsf_low;
            hb->reported_rssi = last_rx_rssi.load(std::memory_order_relaxed);
            hb->reported_snr = last_rx_snr.load(std::memory_order_relaxed);
            hb->thermal_delta = cached_thermal_delta.load(std::memory_order_relaxed);

            dot11->seq_ctrl = static_cast<uint16_t>((tx_seq & 0x0FFF) << 4);
            radio->send_packet(tx_frame.data(), tx_frame.size());
        };

        if ((tx_seq % 50) == 0) {
            auto thermal = radio->GetThermalStatus();
            if (thermal.valid) {
                cached_thermal_delta.store(
                    static_cast<int8_t>(thermal.raw - thermal.baseline),
                    std::memory_order_relaxed);
            }
        }

        if (master_tx_mode || is_locked.load(std::memory_order_relaxed)) {
            if (band_changed) {
                // Bascule inter-bande (580 ms) : double Heartbeat à 490 ms et 515 ms
                std::this_thread::sleep_until(slot_start + std::chrono::milliseconds(490));
                send_heartbeat();
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
                send_heartbeat();
            } else {
                // Saut intra-bande (90 ms) : double Heartbeat à 52 ms et 64 ms
                std::this_thread::sleep_until(slot_start + std::chrono::milliseconds(52));
                send_heartbeat();
                std::this_thread::sleep_for(std::chrono::milliseconds(12));
                send_heartbeat();
            }
        }

        int64_t corr = phase_correction_us.exchange(0, std::memory_order_relaxed);
        auto next_wakeup = slot_start + std::chrono::milliseconds(current_dwell) + std::chrono::microseconds(corr);

        // Attente interrompable par l'acquisition initiale (SEARCH -> LOCKED)
        while (g_running.load(std::memory_order_relaxed) &&
               std::chrono::steady_clock::now() < next_wakeup) {
            if (force_wakeup_now.exchange(false, std::memory_order_relaxed)) {
                uint32_t remaining_ms = (intra_dwell_ms > 58) ? (intra_dwell_ms - 58) : 32;
                next_wakeup = std::chrono::steady_clock::now() + std::chrono::milliseconds(remaining_ms);
            }
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
    }

    // 6. Arrêt propre et affichage du bilan par canal sur les 38 fréquences
    std::cout << "\n\nArrêt de la boucle RX et fermeture de sync_trace.csv...\n";
    if (trace_file.is_open()) {
        std::lock_guard<std::mutex> tlock(trace_mtx);
        trace_file.flush();
        trace_file.close();
    }

    radio->StopRxLoop();
    if (rx_thread.joinable()) rx_thread.join();
    if (stats_thread.joinable()) stats_thread.join();

    std::cout << "\n=== Bilan spectral par canal (38 canaux) ===\n";
    std::cout << "Idx | Canal | Bande | Paquets RX | RSSI moy | SNR moy | PER (%)\n";
    {
        std::lock_guard<std::mutex> lock(stats_mtx);
        for (size_t i = 0; i < 38; ++i) {
            uint8_t ch = hop_sequence[i];
            const auto& st = channel_stats[i];
            std::cout << std::setw(3) << i << " | "
                      << std::setw(5) << int(ch) << " | "
                      << std::setw(5) << (is_5ghz(ch) ? "5G" : "2.4G") << " | "
                      << std::setw(10) << st.rx_packets << " | "
                      << std::setw(8) << std::fixed << std::setprecision(1) << st.avg_rssi() << " | "
                      << std::setw(7) << std::fixed << std::setprecision(1) << st.avg_snr() << " | "
                      << std::setw(6) << std::fixed << std::setprecision(1) << (st.per() * 100.0) << "%\n";
        }
    }

    radio->Stop();
    radio.reset();

    libusb_release_interface(handle, 0);
    libusb_close(handle);
    libusb_exit(usb_ctx);

    return 0;
}

