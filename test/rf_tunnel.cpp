/*

g++ -std=c++20 -O2 rf_tunnel.cpp -I../devourer/src -L../devourer/build -ldevourer -lusb-1.0 -lpthread -o rf_tunnel

sudo ./rf_tunnel --master

gst-launch-1.0 udpsrc port=5600 caps="application/x-rtp,media=video,encoding-name=H265,payload=96" ! \
  rtpjitterbuffer latency=30 do-lost=true drop-on-latency=true ! \
  rtph265depay ! h265parse ! avdec_h265 output-corrupt=false ! autovideosink sync=false

gst-launch-1.0 udpsrc port=5600 caps="application/x-rtp,media=video,clock-rate=90000,encoding-name=H265,payload=96,ssrc=(uint)123456" ! \
  rtpstorage size-time=220000000 ! \
  rtpssrcdemux ! application/x-rtp,payload=96,clock-rate=90000,media=video,encoding-name=H265 ! \
  rtpjitterbuffer latency=30 do-lost=true ! \
  rtpulpfecdec pt=122 ! \
  rtpptdemux ! application/x-rtp,payload=96,clock-rate=90000,media=video,encoding-name=H265 ! \
  rtph265depay ! h265parse ! avdec_h265 output-corrupt=false ! autovideosink sync=false

sudo ./rf_tunnel --slave

gst-launch-1.0 -v videotestsrc is-live=true pattern=ball ! \
  video/x-raw,width=640,height=480,framerate=30/1 ! \
  videoconvert ! video/x-raw,format=I420 ! \
  x265enc tune=zerolatency bitrate=1800 speed-preset=ultrafast key-int-max=15 \
    option-string="keyint=15:repeat-headers=1:bframes=0:scenecut=0:slices=4:vbv-maxrate=1800:vbv-bufsize=300" ! \
  rtph265pay config-interval=1 pt=96 mtu=1100 aggregate-mode=zero-latency ! \
  udpsink host=127.0.0.1 port=5600 sync=false

gst-launch-1.0 videotestsrc is-live=true pattern=ball ! \
  video/x-raw,width=640,height=480,framerate=30/1 ! \
  x265enc tune=zerolatency bitrate=1800 speed-preset=ultrafast key-int-max=30 ! \
  rtph265pay ssrc=123456 config-interval=1 pt=96 mtu=1100 ! \
  rtpulpfecenc percentage=30 pt=122 ! \
  udpsink host=127.0.0.1 port=5600 sync=false

ssh pprz@10.0.0.2

*/
#include "WiFiDriver.h"
#include "IRtlRadio.h"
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
#include <netinet/in.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

constexpr uint16_t USB_VID  = 0x0b05;
constexpr uint16_t USB_PID  = 0x17d2;
constexpr uint8_t  CHAN_5G  = 149;
constexpr uint16_t FPV_PORT = 5600;       // Port UDP FPV H.265
constexpr uint32_t HB_MAGIC = 0x48425431; // "HBT1"

constexpr std::array<uint8_t, 4> SAFE_CHANS = {149, 36, 100, 6};

enum PktType : uint8_t { PKT_HEARTBEAT = 0x01, PKT_IP_TUNNEL = 0x02, PKT_FPV_UDP = 0x03 };

constexpr std::array<uint8_t, 24> MAC_HEADER = {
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
    uint8_t  link_ok     = 0;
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
    if (sock >= 0) { ifr.ifr_mtu = 1280; ioctl(sock, SIOCSIFMTU, &ifr); close(sock); }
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
                *(ip + i + 2) = max_mss >> 8; *(ip + i + 3) = max_mss & 0xFF;
                uint16_t csum = (*(ip + ihl + 16) << 8) | *(ip + ihl + 17);
                uint32_t sum = (~csum & 0xFFFF) + (~cur_mss & 0xFFFF) + max_mss;
                sum = (sum & 0xFFFF) + (sum >> 16); csum = ~(sum + (sum >> 16));
                *(ip + ihl + 16) = csum >> 8; *(ip + ihl + 17) = csum & 0xFF;
            }
            break;
        }
        i += opt_len;
    }
}
class RadioEngine {
public:
    std::atomic<uint8_t>  current_chan{CHAN_5G}, requested_chan{CHAN_5G};
    std::atomic<int8_t>   last_rssi{-100}, last_snr{0}, remote_rssi{-100}, remote_snr{0};
    std::atomic<bool>     remote_link_ok{false};
    std::atomic<int64_t>  last_rx_ms{0};
    std::atomic<uint32_t> rx_raw_cnt{0}, tx_ok_cnt{0}, fpv_pkts{0};
    std::vector<uint8_t>  rtap_hdr;

    ~RadioEngine() {
        usb_stop_ = true;
        if (radio_) { radio_->StopRxLoop(); radio_->Stop(); }
        if (rx_thread_.joinable()) rx_thread_.join();
        if (usb_thread_.joinable()) usb_thread_.join();
    }

    bool init(int tun_fd, int udp_fd, const sockaddr_in& fpv_dst) {
        tun_fd_ = tun_fd; udp_fd_ = udp_fd; fpv_dst_ = fpv_dst;
        auto logger = std::make_shared<Logger>();
        logger->set_level(Logger::Level::Error);

        libusb_init(&ctx_);
        handle_ = libusb_open_device_with_vid_pid(ctx_, USB_VID, USB_PID);
        if (!handle_ || devourer::claim_interface_reset_reopen(ctx_, handle_, logger, true, usb_lock_) != 0)
            return false;

        driver_ = std::make_unique<WiFiDriver>(logger);
        radio_  = driver_->CreateRadio(handle_, nullptr, usb_lock_);
        if (!radio_) return false;

        rtap_hdr = {0x00, 0x00, 0x0a, 0x00, 0x00, 0x80, 0x00, 0x00, 0x08, 0x00};
        radio_->SetTxMode(devourer::parse_tx_mode_str("MCS3/20/SGI"));
        radio_->InitWrite(SelectedChannel{CHAN_5G, 0, CHANNEL_WIDTH_20});
        if (auto* rtl = dynamic_cast<IRtlRadio*>(radio_.get())) rtl->SetCcaGates(true, true);

        usb_thread_ = std::thread([this]() {
            while (!usb_stop_) { struct timeval tv{0, 100000}; libusb_handle_events_timeout_completed(ctx_, &tv, nullptr); }
        });
        rx_thread_ = std::thread([this]() {
            radio_->StartRxLoop([this](const Packet& pkt) { on_rx(pkt); });
        });
        return true;
    }

    void send_batch(const std::vector<TxPacketView>& views) {
        std::lock_guard<std::mutex> lk(tx_mtx_);
        try {
            size_t ok = radio_->send_packets(views.data(), views.size());
            tx_ok_cnt += static_cast<uint32_t>(ok);
            fpv_pkts  += static_cast<uint32_t>(ok);
        } catch (const std::exception&) {}
    }

    void send_ctrl(PktType type, const void* data, size_t len) {
        std::vector<uint8_t> buf = rtap_hdr;
        buf.insert(buf.end(), MAC_HEADER.begin(), MAC_HEADER.end());
        buf.push_back(static_cast<uint8_t>(type));
        if (type == PKT_IP_TUNNEL) {
            uint32_t m = HB_MAGIC;
            buf.insert(buf.end(), reinterpret_cast<uint8_t*>(&m), reinterpret_cast<uint8_t*>(&m) + 4);
        }
        buf.insert(buf.end(), static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + len);
        std::lock_guard<std::mutex> lk(tx_mtx_);
        try { if (radio_->send_packet(buf.data(), buf.size())) tx_ok_cnt++; } catch (const std::exception&) {}
    }

    void switch_channel(uint8_t new_chan) {
        if (current_chan == new_chan) return;
        std::lock_guard<std::mutex> lk(tx_mtx_);
        try { radio_->FastRetune(new_chan); current_chan = new_chan; } catch (const std::exception&) {}
    }

    static int64_t now_ms() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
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

        last_rssi  = static_cast<int8_t>(static_cast<int>(std::max(*pkt.RxAtrib.rssi, *(pkt.RxAtrib.rssi + 1))) - 100);
        last_snr   = std::max(*pkt.RxAtrib.snr, *(pkt.RxAtrib.snr + 1));
        last_rx_ms = now_ms();

        uint8_t type = *(it - 1);
        size_t avail = static_cast<size_t>(end - it);
        size_t fcs   = pkt.RxAtrib.fcs_present ? 4 : 0;

        if (type == PKT_HEARTBEAT && avail >= sizeof(HeartbeatMsg)) {
            const auto* hb = reinterpret_cast<const HeartbeatMsg*>(it);
            remote_rssi = hb->peer_rssi; remote_snr = hb->peer_snr; remote_link_ok = (hb->link_ok != 0);
            requested_chan.store((hb->next_chan != hb->active_chan) ? hb->next_chan : hb->active_chan);
        } else if (type == PKT_FPV_UDP && avail > 4 + fcs) {
            sendto(udp_fd_, it + 4, avail - 4 - fcs, MSG_DONTWAIT, reinterpret_cast<const sockaddr*>(&fpv_dst_), sizeof(fpv_dst_));
            fpv_pkts++;
        } else if (type == PKT_IP_TUNNEL && avail > 4 + fcs) {
            write(tun_fd_, it + 4, avail - 4 - fcs);
        }
    }

    int tun_fd_{-1}, udp_fd_{-1};
    sockaddr_in fpv_dst_{};
    std::atomic<bool> usb_stop_{false};
    libusb_context* ctx_{nullptr};
    libusb_device_handle* handle_{nullptr};
    std::shared_ptr<devourer::UsbDeviceLock> usb_lock_;
    std::unique_ptr<WiFiDriver> driver_;
    std::shared_ptr<IRadio> radio_;
    std::mutex tx_mtx_;
    std::thread usb_thread_, rx_thread_;
};
int main(int argc, char** argv) {
    bool is_master     = (argc > 1 && std::string(*(argv + 1)) == "--master");
    const char* tun_ip = is_master ? "10.0.0.1/24" : "10.0.0.2/24";

    int tun_fd = setup_tun("tun0", tun_ip);
    if (tun_fd < 0) return 1;

    int udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    int rcv_buf = 2 * 1024 * 1024;
    setsockopt(udp_fd, SOL_SOCKET, SO_RCVBUF, &rcv_buf, sizeof(rcv_buf));
    setsockopt(udp_fd, SOL_SOCKET, SO_SNDBUF, &rcv_buf, sizeof(rcv_buf));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(FPV_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (!is_master) bind(udp_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));

    int console_fd    = dup(STDOUT_FILENO);
    FILE* console_out = fdopen(console_fd, "w");
    std::freopen("/dev/null", "w", stdout);

    RadioEngine engine;
    if (!engine.init(tun_fd, udp_fd, addr)) {
        std::fprintf(console_out, "Erreur : Adaptateur 0b05:17d2 introuvable\n");
        return 1;
    }

    std::atomic<bool> running{true};

    std::thread tun_thread([&]() {
        std::array<uint8_t, 1600> ip_buf{};
        while (running) {
            ssize_t n = read(tun_fd, ip_buf.data(), ip_buf.size());
            if (n > 0) { clamp_tcp_mss(ip_buf.data(), static_cast<size_t>(n), 1200); engine.send_ctrl(PKT_IP_TUNNEL, ip_buf.data(), n); }
        }
    });

    // Thread FPV zéro-copie par lots + duplication sélective des NALU H.265 critiques (IDR/VPS/SPS/PPS)
    std::thread fpv_thread([&]() {
        if (is_master) return;
        constexpr size_t BATCH = 8, MAX_UDP = 1400;
        std::vector<uint8_t> prefix = engine.rtap_hdr;
        prefix.insert(prefix.end(), MAC_HEADER.begin(), MAC_HEADER.end());
        prefix.push_back(PKT_FPV_UDP);
        uint32_t m = HB_MAGIC;
        prefix.insert(prefix.end(), reinterpret_cast<uint8_t*>(&m), reinterpret_cast<uint8_t*>(&m) + 4);
        const size_t hlen = prefix.size();

        std::array<std::vector<uint8_t>, BATCH> bufs;
        std::array<iovec, BATCH> iovs{};
        std::array<mmsghdr, BATCH> msgs{};
        for (size_t i = 0; i < BATCH; ++i) {
            bufs.at(i) = prefix;
            bufs.at(i).resize(hlen + MAX_UDP);
            iovs.at(i).iov_base = bufs.at(i).data() + hlen;
            iovs.at(i).iov_len  = MAX_UDP;
            msgs.at(i).msg_hdr.msg_iov    = &iovs.at(i);
            msgs.at(i).msg_hdr.msg_iovlen = 1;
        }

        while (running) {
            int cnt = recvmmsg(udp_fd, msgs.data(), BATCH, MSG_WAITFORONE, nullptr);
            if (cnt > 0) {
                std::vector<TxPacketView> views;
                views.reserve(cnt * 2);
                for (int i = 0; i < cnt; ++i) {
                    size_t ulen = msgs.at(i).msg_len;
                    const uint8_t* uptr = bufs.at(i).data() + hlen;
                    views.push_back({bufs.at(i).data(), hlen + ulen});
                    if (ulen > 14) {
                        uint8_t nalu = (*(uptr + 12) >> 1) & 0x3F;
                        if (nalu == 49) nalu = *(uptr + 14) & 0x3F;
                        if (nalu >= 16 && nalu <= 34) views.push_back({bufs.at(i).data(), hlen + ulen});
                    }
                }
                engine.send_batch(views);
            }
        }
    });

    uint32_t seq = 0; uint8_t target_chan = CHAN_5G; int announce_cnt = 0, jam_cnt = 0; size_t safe_idx = 0;
    int64_t last_print_ms = 0, last_hop_ms = 0;

    while (running) {
        int64_t now = RadioEngine::now_ms();
        int64_t silence = (engine.last_rx_ms > 0) ? (now - engine.last_rx_ms) : 999999;
        bool link_up = (silence < 500);
        bool raw_jam = !link_up || !engine.remote_link_ok || (engine.last_snr < 14) || (engine.remote_snr < 14);
        jam_cnt = raw_jam ? (jam_cnt + 1) : 0;
        bool jammed = (jam_cnt >= 3);

        if (is_master) {
            if (announce_cnt > 0) { if (--announce_cnt == 0) engine.switch_channel(target_chan); }
            else if (engine.last_rx_ms > 0 && jammed && (now - last_hop_ms) >= 350) {
                last_hop_ms = now;
                uint8_t next_ch = SAFE_CHANS.at(++safe_idx % SAFE_CHANS.size());
                if (next_ch == engine.current_chan) next_ch = SAFE_CHANS.at(++safe_idx % SAFE_CHANS.size());
                target_chan = next_ch;
                if (link_up) announce_cnt = 2; else engine.switch_channel(target_chan);
            }
        } else {
            uint8_t req = engine.requested_chan.load();
            if (link_up && req != engine.current_chan) engine.switch_channel(req);
            else if (!link_up && engine.last_rx_ms > 0 && (now - last_hop_ms) >= 350) {
                last_hop_ms = now;
                uint8_t next_ch = SAFE_CHANS.at(++safe_idx % SAFE_CHANS.size());
                if (next_ch == engine.current_chan) next_ch = SAFE_CHANS.at(++safe_idx % SAFE_CHANS.size());
                engine.requested_chan.store(next_ch); engine.switch_channel(next_ch);
            }
        }

        HeartbeatMsg hb{HB_MAGIC, seq++, engine.current_chan.load(), target_chan,
                        engine.last_rssi.load(), engine.last_snr.load(), static_cast<uint8_t>(link_up ? 1 : 0)};
        engine.send_ctrl(PKT_HEARTBEAT, &hb, sizeof(hb));

        if (now - last_print_ms >= 1000) {
            last_print_ms = now;
            std::fprintf(console_out, "\r[%s] CH:%3d | RSSI:%3d/%3ddBm SNR:%2d/%2ddB | TX:%u RX:%u FPV:%u   ",
                link_up ? "OK   " : "PERTE", engine.current_chan.load(),
                engine.last_rssi.load(), engine.remote_rssi.load(),
                engine.last_snr.load(), engine.remote_snr.load(),
                engine.tx_ok_cnt.load(), engine.rx_raw_cnt.load(), engine.fpv_pkts.load());
            std::fflush(console_out);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    tun_thread.join(); fpv_thread.join();
    return 0;
}

