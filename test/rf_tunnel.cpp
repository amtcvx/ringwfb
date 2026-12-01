/*

g++ -std=c++20 -O2 rf_tunnel.cpp -I../devourer/src -L../devourer/build -ldevourer -lusb-1.0 -lpthread -o rf_tunnel

sudo ./rf_tunnel --master

sudo ./rf_tunnel --slave

ssh pprz@10.0.0.2

*/
#include "WiFiDriver.h"
#include "RxPacket.h"
#include "RadiotapBuilder.h"
#include "UsbOpen.h"
#include <libusb-1.0/libusb.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <linux/if.h>
#include <linux/if_tun.h>
#include <mutex>
#include <string>
#include <sys/ioctl.h>
#include <thread>
#include <unistd.h>
#include <vector>

constexpr uint16_t USB_VID  = 0x0b05;
constexpr uint16_t USB_PID  = 0x17d2;
constexpr uint8_t  CHAN_5G  = 149;        // Canal nominal 5 GHz
constexpr uint8_t  CHAN_2G  = 6;          // Canal de secours / RDV 2.4 GHz
constexpr uint32_t HB_MAGIC = 0x48425431; // "HBT1"

const std::vector<uint8_t> SCAN_LIST = {
    149, 153, 157, 161, 165, 36, 40, 44, 48, 52, 56, 60, 64,
    100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
    1, 6, 11, 13
};

enum PktType : uint8_t { PKT_HEARTBEAT = 0x01, PKT_IP_TUNNEL = 0x02 };

// 10 octets Radiotap (TX_FLAGS rate-less) + 24 octets 802.11 Probe-Req (identique à txdemo)
constexpr std::array<uint8_t, 34> TX_HEADER = {
    0x00, 0x00, 0x0a, 0x00, 0x00, 0x80, 0x00, 0x00, 0x08, 0x00, // Radiotap TX_FLAGS
    0x40, 0x00, 0x00, 0x00,                                     // FC: Mgmt/Probe-Req
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff,                         // Addr1: Broadcast
    0x57, 0x42, 0x75, 0x05, 0xd6, 0x00,                         // Addr2: SA
    0x57, 0x42, 0x75, 0x05, 0xd6, 0x00,                         // Addr3: BSSID
    0x80, 0x00                                                  // Seq Ctrl
};

#pragma pack(push, 1)
struct HeartbeatMsg {
    uint32_t magic       = HB_MAGIC;
    uint32_t seq         = 0;
    uint8_t  active_chan = CHAN_5G;
    uint8_t  next_chan   = CHAN_5G;
    int8_t   peer_rssi   = -100;
    int8_t   peer_snr    = 0;
};
#pragma pack(pop)

static int setup_tun(const char* name, const char* cidr) {
    int fd = open("/dev/net/tun", O_RDWR);
    if (fd < 0) return -1;
    struct ifreq ifr{};
    ifr.ifr_flags = IFF_TUN | IFF_NO_PI;
    std::strncpy(ifr.ifr_name, name, IFNAMSIZ);
    if (ioctl(fd, TUNSETIFF, &ifr) < 0) { close(fd); return -1; }
    std::string cmd = "ip addr add " + std::string(cidr) + " dev " + name +
                      " && ip link set dev " + name + " mtu 1400 up";
    std::system(cmd.c_str());
    return fd;
}
class RadioEngine {
public:
    std::atomic<uint8_t>  current_chan{CHAN_5G};
    std::atomic<int8_t>   last_rssi{-100};
    std::atomic<int8_t>   last_snr{0};
    std::atomic<int8_t>   remote_rssi{-100};
    std::atomic<int8_t>   remote_snr{0};
    std::atomic<int64_t>  last_rx_ms{0};
    std::atomic<uint32_t> rx_raw_cnt{0};
    std::atomic<uint32_t> tx_ok_cnt{0};

    ~RadioEngine() {
        usb_stop_ = true;
        if (radio_) {
            radio_->StopRxLoop();
            radio_->Stop();
        }
        if (rx_thread_.joinable()) rx_thread_.join();
        if (usb_thread_.joinable()) usb_thread_.join();
    }

    bool init(int tun_fd) {
        tun_fd_ = tun_fd;
        setenv("DEVOURER_RX_NOISE_FLOOR", "1", 1);

        auto logger = std::make_shared<Logger>();
        logger->set_level(Logger::Level::Error);

        libusb_init(&ctx_);
        handle_ = libusb_open_device_with_vid_pid(ctx_, USB_VID, USB_PID);
        if (!handle_) return false;

        if (devourer::claim_interface_reset_reopen(ctx_, handle_, logger, true, usb_lock_) != 0)
            return false;

        driver_ = std::make_unique<WiFiDriver>(logger);
        radio_  = driver_->CreateRadio(handle_, nullptr, usb_lock_);
        if (!radio_) return false;

        // 1. SetTxMode AVANT InitWrite (20 MHz + SGI + STBC 2 antennes)
        auto mode = devourer::parse_tx_mode_str("MCS0/20/SGI");
        mode.stbc = 1;
        radio_->SetTxMode(mode);

        // 2. InitWrite EN SECOND
        radio_->InitWrite(SelectedChannel{CHAN_5G, 0, CHANNEL_WIDTH_20});

        usb_thread_ = std::thread([this]() {
            while (!usb_stop_) {
                struct timeval tv{0, 100000};
                libusb_handle_events_timeout_completed(ctx_, &tv, nullptr);
            }
        });

        rx_thread_ = std::thread([this]() {
            radio_->StartRxLoop([this](const Packet& pkt) { on_rx(pkt); });
        });

        return true;
    }

    void send_frame(PktType type, const void* data, size_t len) {
        std::vector<uint8_t> buf(TX_HEADER.begin(), TX_HEADER.end());
        buf.push_back(static_cast<uint8_t>(type));
        if (type == PKT_IP_TUNNEL) {
            uint32_t magic = HB_MAGIC;
            const auto* mptr = reinterpret_cast<const uint8_t*>(&magic);
            buf.insert(buf.end(), mptr, mptr + sizeof(magic));
        }
        const auto* ptr = static_cast<const uint8_t*>(data);
        buf.insert(buf.end(), ptr, ptr + len);

        std::lock_guard<std::mutex> lk(tx_mtx_);
        if (radio_->send_packet(buf.data(), buf.size())) tx_ok_cnt++;
    }

    void switch_channel(uint8_t new_chan) {
        if (current_chan == new_chan) return;
        std::lock_guard<std::mutex> lk(tx_mtx_);
        radio_->FastRetune(new_chan);
        current_chan = new_chan;
    }

    uint8_t micro_scan() {
        uint8_t saved_chan = current_chan.load();
        uint8_t prev_band  = (saved_chan > 14) ? 5 : 2;
        uint8_t best_chan  = saved_chan;
        int best_score     = -9999;

        for (uint8_t ch : SCAN_LIST) {
            if (ch == saved_chan) continue;
            uint8_t band = (ch > 14) ? 5 : 2;
            {
                std::lock_guard<std::mutex> lk(tx_mtx_);
                radio_->FastRetune(ch);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds((band != prev_band) ? 15 : 6));
            prev_band = band;

            auto qual = radio_->GetRxQuality();
            int noise = (qual.abs_noise_floor_dbm < 0)
                            ? static_cast<int>(qual.abs_noise_floor_dbm)
                            : static_cast<int>(qual.noise_floor_dbm);
            int score = -noise + ((band == 5) ? 10 : 0);
            if (score > best_score) { best_score = score; best_chan = ch; }
        }

        {
            std::lock_guard<std::mutex> lk(tx_mtx_);
            radio_->FastRetune(saved_chan);
        }
        return best_chan;
    }

    static int64_t now_ms() {
        using namespace std::chrono;
        return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    }

private:
    void on_rx(const Packet& pkt) {
        if (pkt.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX || pkt.RxAtrib.crc_err) return;
        rx_raw_cnt++;

        const uint8_t* begin = pkt.Data.data();
        const uint8_t* end   = begin + pkt.Data.size();
        const std::array<uint8_t, 4> sig = {0x31, 0x54, 0x42, 0x48}; // HB_MAGIC LE

        auto it = std::search(begin, end, sig.begin(), sig.end());
        if (it == end || it == begin) return;

        uint8_t raw_rssi = std::max(*pkt.RxAtrib.rssi, *(pkt.RxAtrib.rssi + 1));
        last_rssi  = static_cast<int8_t>(static_cast<int>(raw_rssi) - 100);
        last_snr   = std::max(*pkt.RxAtrib.snr, *(pkt.RxAtrib.snr + 1));
        last_rx_ms = now_ms();

        uint8_t type = *(it - 1);
        size_t avail = static_cast<size_t>(end - it);
        size_t fcs_len = pkt.RxAtrib.fcs_present ? 4 : 0;

        if (type == PKT_HEARTBEAT && avail >= sizeof(HeartbeatMsg)) {
            const auto* hb = reinterpret_cast<const HeartbeatMsg*>(it);
            remote_rssi = hb->peer_rssi;
            remote_snr  = hb->peer_snr;
            uint8_t desired = (hb->next_chan != hb->active_chan) ? hb->next_chan : hb->active_chan;
            if (desired != current_chan) switch_channel(desired);
        } else if (type == PKT_IP_TUNNEL && avail > 4 + fcs_len) {
            write(tun_fd_, it + 4, avail - 4 - fcs_len);
        }
    }

    int tun_fd_{-1};
    std::atomic<bool> usb_stop_{false};
    libusb_context* ctx_{nullptr};
    libusb_device_handle* handle_{nullptr};
    std::shared_ptr<devourer::UsbDeviceLock> usb_lock_;
    std::unique_ptr<WiFiDriver> driver_;
    std::shared_ptr<IRadio> radio_;
    std::mutex tx_mtx_;
    std::thread usb_thread_;
    std::thread rx_thread_;
};
int main(int argc, char** argv) {
    bool is_master     = (argc > 1 && std::string(*(argv + 1)) == "--master");
    const char* tun_ip = is_master ? "10.0.0.1/24" : "10.0.0.2/24";

    int tun_fd = setup_tun("tun0", tun_ip);
    if (tun_fd < 0) {
        std::cerr << "Erreur /dev/net/tun (lancer avec sudo)\n";
        return 1;
    }

    int console_fd    = dup(STDOUT_FILENO);
    FILE* console_out = fdopen(console_fd, "w");
    std::freopen("/dev/null", "w", stdout);

    RadioEngine engine;
    if (!engine.init(tun_fd)) {
        std::fprintf(console_out, "Erreur : Adaptateur 0b05:17d2 introuvable\n");
        return 1;
    }

    std::atomic<bool> running{true};
    std::thread tun_thread([&]() {
        std::array<uint8_t, 1600> ip_buf{};
        while (running) {
            ssize_t n = read(tun_fd, ip_buf.data(), ip_buf.size());
            if (n > 0) engine.send_frame(PKT_IP_TUNNEL, ip_buf.data(), n);
        }
    });

    uint32_t seq = 0;
    uint8_t target_chan = CHAN_5G;
    int announce_cnt = 0;
    int64_t last_print_ms = 0;

    while (running) {
        int64_t now     = RadioEngine::now_ms();
        int64_t silence = (engine.last_rx_ms > 0) ? (now - engine.last_rx_ms) : 999999;
        bool link_up    = (silence < 300);

        if (is_master) {
            if (announce_cnt > 0) {
                if (--announce_cnt == 0) engine.switch_channel(target_chan);
            } else if (!link_up) {
                // Cycle 6 s : 4000 ms sur CH:149 (5 GHz) + 2000 ms sur CH:6 (2.4 GHz)
                target_chan = ((now % 6000) < 4000) ? CHAN_5G : CHAN_2G;
                engine.switch_channel(target_chan);
            } else if (engine.last_snr < 11) {
                target_chan  = engine.micro_scan();
                announce_cnt = 4;
            }
        } else if (!link_up) {
            // Cycle 2.5 s : 2000 ms sur CH:149 (5 GHz) + 500 ms sur CH:6 (2.4 GHz)
            uint8_t want_ch = ((now % 2500) < 2000) ? CHAN_5G : CHAN_2G;
            engine.switch_channel(want_ch);
        }

        HeartbeatMsg hb{HB_MAGIC, seq++, engine.current_chan.load(), target_chan,
                        engine.last_rssi.load(), engine.last_snr.load()};
        engine.send_frame(PKT_HEARTBEAT, &hb, sizeof(hb));

        if (now - last_print_ms >= 1000) {
            last_print_ms = now;
            const char* state = link_up ? "OK   " : "PERTE";
            std::fprintf(console_out,
                "\r[%s] CH:%3d | Local RSSI:%4ddBm SNR:%2ddB | Peer RSSI:%4ddBm SNR:%2ddB | TX:%u RX:%u   ",
                state, engine.current_chan.load(),
                engine.last_rssi.load(), engine.last_snr.load(),
                engine.remote_rssi.load(), engine.remote_snr.load(),
                engine.tx_ok_cnt.load(), engine.rx_raw_cnt.load());
            std::fflush(console_out);
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }

    tun_thread.join();
    return 0;
}

