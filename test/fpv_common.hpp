#pragma once

#include "WiFiDriver.h"
#include "RxPacket.h"
#include "logger.h"

#include <libusb-1.0/libusb.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#include <fcntl.h>
#include <cstring>
#include <vector>
#include <chrono>
#include <thread>
#include <mutex>
#include <atomic>
#include <iostream>
#include <algorithm>
#include <memory>

using namespace std::chrono;

// Identifiants matériels ASUS USB-AC56 (Realtek RTL8812AU / Jaguar1)
constexpr uint16_t USB_VID   = 0x0b05;
constexpr uint16_t USB_PID   = 0x17d2;
constexpr int      UDP_PORT  = 5600;
constexpr uint16_t FPV_MAGIC = 0x4650; // "FP"

enum PacketType : uint8_t {
    PKT_VIDEO     = 0x01,
    PKT_PROBE     = 0x02,
    PKT_HOP       = 0x03,
    PKT_TELEMETRY = 0x04
};

#pragma pack(push, 1)
struct FpvHeader {
    uint16_t magic;
    uint8_t  type;
    uint16_t seq;
    uint8_t  channel;
    int8_t   rssi;
    int8_t   snr;
    uint8_t  loss_pct;
};
#pragma pack(pop)

// En-tête Radiotap minimal (MCS 2, 20 MHz, Short GI) + En-tête 802.11 Data
const uint8_t RADIOTAP_HDR[] = {
    0x00, 0x00, 0x0d, 0x00, 0x00, 0x80, 0x08, 0x00, 0x08, 0x00, 0x37, 0x00, 0x02
};

const uint8_t IEEE80211_HDR[] = {
    0x08, 0x01, 0x00, 0x00,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, // Dest: Broadcast
    0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, // Src
    0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, // BSSID
    0x00, 0x00
};

struct ChannelScore {
    uint8_t ch;
    int8_t  rssi  = -95;
    int8_t  snr   = 0;
    int     score = -100;
    steady_clock::time_point last_update;
};

struct RadioContext {
    std::shared_ptr<IRadio> radio;
    std::mutex              mtx;
    std::atomic<uint8_t>    active_ch{149};
    std::atomic<bool>       running{true};

    // Ordres délégués hors du callback USB RX (évite LIBUSB_ERROR_BUSY)
    std::atomic<uint8_t>    pending_ch{0};
    std::atomic<uint8_t>    pending_probe_ch{0};

    int                     udp_sock = -1;
    sockaddr_in             ground_addr{};

    std::atomic<int8_t>     last_rssi{-95};
    std::atomic<int8_t>     last_snr{0};
    std::atomic<uint8_t>    last_loss{0};
    steady_clock::time_point last_rx_time = steady_clock::now();

    std::vector<ChannelScore> channels = {
        {1}, {6}, {11},                 // Bande 2.4 GHz (portée / pénétration)
        {36}, {44}, {100}, {149}, {165} // Bande 5 GHz (faible interférence)
    };

    void set_channel(uint8_t ch) {
        std::lock_guard<std::mutex> lock(mtx);
        uint8_t prev = active_ch.load();
        if (prev == ch) return;

        bool same_band = ((prev < 36 && ch < 36) || (prev >= 36 && ch >= 36));
        try {
            if (same_band) {
                // Saut ultra-rapide intra-bande (0 à 1 ms)
                radio->FastRetune(ch);
            } else {
                // Basculement inter-bande 5 GHz <-> 2.4 GHz (calibration IQK)
                SelectedChannel sc{};
                sc.Channel       = ch;
                sc.ChannelOffset = 0;
                sc.ChannelWidth  = CHANNEL_WIDTH_20;
                radio->SetMonitorChannel(sc);
            }
            active_ch.store(ch);
        } catch (const std::exception& e) {
            std::cerr << "[WARN] Echec changement canal " << (int)ch << ": " << e.what() << std::endl;
        }
    }

    void send_frame(uint8_t type, uint16_t seq, uint8_t target_ch,
                    int8_t rssi, int8_t snr, uint8_t loss,
                    const uint8_t* payload, size_t len) {
        FpvHeader fhdr{FPV_MAGIC, type, htons(seq), target_ch, rssi, snr, loss};
        std::vector<uint8_t> frame;
        frame.reserve(sizeof(RADIOTAP_HDR) + sizeof(IEEE80211_HDR) + sizeof(FpvHeader) + len);

        frame.insert(frame.end(), RADIOTAP_HDR, RADIOTAP_HDR + sizeof(RADIOTAP_HDR));
        frame.insert(frame.end(), IEEE80211_HDR, IEEE80211_HDR + sizeof(IEEE80211_HDR));
        frame.insert(frame.end(), reinterpret_cast<uint8_t*>(&fhdr),
                     reinterpret_cast<uint8_t*>(&fhdr) + sizeof(FpvHeader));
        if (payload && len > 0) {
            frame.insert(frame.end(), payload, payload + len);
        }

        std::lock_guard<std::mutex> lock(mtx);
        radio->send_packet(frame.data(), frame.size());
    }

    static int compute_score(uint8_t ch, int8_t rssi, int8_t snr) {
        bool is_5ghz = (ch >= 36);
        int band_bonus = (is_5ghz && rssi > -80) ? 15 : 0;
        return (snr * 2) + (rssi + 100) + band_bonus;
    }
};

