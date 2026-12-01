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
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

constexpr uint16_t USB_VID  = 0x0b05;
constexpr uint16_t USB_PID  = 0x17d2;
constexpr uint8_t  CHAN_5G  = 149;        // Canal nominal 5 GHz
constexpr uint8_t  CHAN_2G  = 6;          // Canal de secours 2.4 GHz
constexpr uint32_t HB_MAGIC = 0x48425431; // "HBT1"

const std::vector<uint8_t> SCAN_LIST = {
    149, 153, 157, 161, 165, 36, 40, 44, 48, 52, 56, 60, 64,
    100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
    1, 6, 11, 13
};

enum PktType : uint8_t { PKT_HEARTBEAT = 0x01, PKT_IP_TUNNEL = 0x02 };

// 10 octets Radiotap (TX_FLAGS rate-less) + 24 octets 802.11 Probe-Req
constexpr std::array<uint8_t, 34> TX_HEADER = {
    0x00, 0x00, 0x0a, 0x00, 0x00, 0x80, 0x00, 0x00, 0x08, 0x00,
    0x40, 0x00, 0x00, 0x00,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0x57, 0x42, 0x75, 0x05, 0xd6, 0x00,
    0x57, 0x42, 0x75, 0x05, 0xd6, 0x00,
    0x80, 0x00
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

    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock >= 0) {
        ifr.ifr_mtu = 1280;
        ioctl(sock, SIOCSIFMTU, &ifr);
        close(sock);
    }
    std::string cmd = "ip addr add " + std::string(cidr) + " dev " + name + " && ip link set dev " + name + " up";
    std::system(cmd.c_str());
    return fd;
}

static void clamp_tcp_mss(uint8_t* ip, size_t len, uint16_t max_mss) {
    if (len < 40 || ((*ip >> 4) != 4) || (*(ip + 9) != 6)) return;
    size_t ihl = (*ip & 0x0F) * 4;
    if (len < ihl + 20 || ((*(ip + ihl + 13) & 0x02) == 0)) return;
    size_t tcp_hdr_len = ((*(ip + ihl + 12) >> 4) & 0x0F) * 4;
    size_t opt_end = std::min(len, ihl + tcp_hdr_len);

    for (size_t i = ihl + 20; i + 4 <= opt_end; ) {
        uint8_t kind = *(ip + i);
        if (kind == 0) break;
        if (kind == 1) { i++; continue; }
        uint8_t opt_len = *(ip + i + 1);
        if (opt_len < 2 || i + opt_len > opt_end) break;
        if (kind == 2 && opt_len == 4) {
            uint16_t cur_mss = (*(ip + i + 2) << 8) | *(ip + i + 3);
            if (cur_mss > max_mss) {
                *(ip + i + 2) = max_mss >> 8;
                *(ip + i + 3) = max_mss & 0xFF;
                uint16_t csum = (*(ip + ihl + 16) << 8) | *(ip + ihl + 17);
                uint32_t sum = (~csum & 0xFFFF) + (~cur_mss & 0xFFFF) + max_mss;
                sum = (sum & 0xFFFF) + (sum >> 16);
                csum = ~(sum + (sum >> 16));
                *(ip + ihl + 16) = csum >> 8;
                *(ip + ihl + 17) = csum & 0xFF;
            }
            break;
        }
        i += opt_len;
    }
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
        if (radio_) { radio_->StopRxLoop(); radio_->Stop(); }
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

        radio_->SetTxMode(devourer::parse_tx_mode_str("MCS0/20/SGI"));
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
        uint8_t best_chan  = (saved_chan == CHAN_5G) ? CHAN_2G : CHAN_5G;
        int best_score     = -9999;

        for (uint8_t ch : SCAN_LIST) {
            if (ch == saved_chan) continue; // Exclut le canal brouillé actuel
            uint8_t band = (ch > 14) ? 5 : 2;
            { std::lock_guard<std::mutex> lk(tx_mtx_); radio_->FastRetune(ch); }
            std::this_thread::sleep_for(std::chrono::milliseconds((band != prev_band) ? 15 : 6));
            prev_band = band;

            auto qual = radio_->GetRxQuality();
            int noise = (qual.abs_noise_floor_dbm < 0)
                            ? static_cast<int>(qual.abs_noise_floor_dbm)
                            : static_cast<int>(qual.noise_floor_dbm);
            int score = -noise + ((band == 5) ? 10 : 0);
            if (score > best_score) { best_score = score; best_chan = ch; }
        }
        { std::lock_guard<std::mutex> lk(tx_mtx_); radio_->FastRetune(saved_chan); }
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
        const std::array<uint8_t, 4> sig = {0x31, 0x54, 0x42, 0x48};
        auto it = std::search(begin, end, sig.begin(), sig.end());
        if (it == end || it == begin) return;

        uint8_t raw_rssi = std::max(*pkt.RxAtrib.rssi, *(pkt.RxAtrib.rssi + 1));
        int8_t pkt_snr   = std::max(*pkt.RxAtrib.snr, *(pkt.RxAtrib.snr + 1));
        last_rssi  = static_cast<int8_t>(static_cast<int>(raw_rssi) - 100);
        last_snr   = (last_snr == 0) ? pkt_snr : static_cast<int8_t>((last_snr * 7 + pkt_snr) / 8);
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
            if (n > 0) {
                clamp_tcp_mss(ip_buf.data(), static_cast<size_t>(n), 1200);
                engine.send_frame(PKT_IP_TUNNEL, ip_buf.data(), n);
            }
        }
    });

    uint32_t seq = 0;
    uint8_t target_chan = CHAN_5G;
    int announce_cnt = 0;
    size_t scan_idx = 0;
    int64_t last_print_ms = 0, last_rdv_ms = 0;

    while (running) {
        int64_t now      = RadioEngine::now_ms();
        int64_t silence  = (engine.last_rx_ms > 0) ? (now - engine.last_rx_ms) : 999999;
        bool link_up     = (silence < 600);
        int8_t worst_snr = std::min(engine.last_snr.load(), engine.remote_snr.load());

        if (is_master) {
            if (announce_cnt > 0) {
                if (--announce_cnt == 0) engine.switch_channel(target_chan);
            } else if ((link_up && worst_snr < 14) || (!link_up && engine.last_rx_ms > 0 && silence >= 600)) {
                target_chan = engine.micro_scan();
                if (link_up) {
                    announce_cnt = 4; // Préavis 100 ms si lien encore audible
                } else {
                    engine.switch_channel(target_chan); // Saut immédiat si brouillage total
                }
            }
        } else if (!link_up && engine.last_rx_ms > 0 && (now - last_rdv_ms) >= 400) {
            last_rdv_ms = now;
            uint8_t next_try = SCAN_LIST.at(scan_idx++ % SCAN_LIST.size());
            if (next_try == engine.current_chan) next_try = SCAN_LIST.at(scan_idx++ % SCAN_LIST.size());
            engine.switch_channel(next_try);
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

