STEP 1
------
https://github.com/Qengineering/Radxa-Zero-3-NPU-Ubuntu24
Radxa_Zero3_NPU_Ubuntu24.img.xz (3.9Gb)
Radxa_Zero3_NPU_Ubuntu24.img  (15.9Gb)
Flash SD 16Gb 

Radxa connect to HDMI + USB keyboard + USB mouse
(Caution with USB Hub !)

Radxa setup using on board wireless chip

connect radxa to wifi hotspot
(using desktop)

connect pc to wifi hotspot
ip address
=> 192.168.42.113/24

sudo nmap -sn 192.168.42.113/24
=> 192.168.42.156

ssh radxa@192.168.42.156
radxa

mkdir Projects
cd Projects
git clone https://github.com/amtcvx/ringwfb.git

cd ringwfb
install devourer described in install.txt
git clone https://github.com/OpenIPC/devourer.git
...

STEP 2
------
sudo apt update
(DO NOT UPGRADE !)

cd ringwfb
git clone https://github.com/roju/rkaiq_3A_server-rk356x.git
cd rkaiq_3A_server-rk356x/

mkdir build && cd build
cmake .. -DRKAIQ_TARGET_SOC=rk356x -DISP_HW_VERSION=-DISP_HW_V21 -DARCH=aarch64 -DCMAKE_INSTALL_PREFIX=/usr
make 

sudo cp rkaiq/all_lib/Release/librkaiq.so /usr/lib/librkaiq.so
sudo cp rkaiq_3A_server/rkaiq_3A_server /usr/bin/rkaiq_3A_server
sudo ldconfig

cd Projects/ringwfb
git clone https://github.com/radxa-pkg/rockchip-iqfiles.git
sudo mkdir -p /etc/iqfiles
sudo cp rockchip-iqfiles/rockchip-iqfiles-rk356x/imx219_rpi-camera-v2_default.json /etc/iqfiles


sudo tee /etc/systemd/system/rkaiq_3A.service > /dev/null << 'EOF'
[Unit]
Description=Enable Rockchip camera engine rkaiq
After=systemd-udev-settle.service
Wants=systemd-udev-settle.service

[Service]
Type=simple
ExecStartPre=/bin/sleep 5
ExecStart=/usr/bin/rkaiq_3A_server
Restart=on-failure
RestartSec=3

[Install]
WantedBy=multi-user.target
EOF


sudo systemctl daemon-reload
sudo systemctl enable rkaiq_3A.service
sudo systemctl start rkaiq_3A.service
sudo systemctl status rkaiq_3A.service

STEP 3
------
sudo apt install -y zram-config

/etc/systemd/journald.conf
SystemMaxUse=50M

/etc/fstab
tmpfs /tmp tmpfs defaults,noatime,nosuid,nodev,mode=1777,size=256M 0 0

STEP 4
------
plug usb/eth

on pc
sudo nmcli connection add type ethernet con-name myusbconnection match.interface-name "enx*" ipv4.addresses "192.168.3.1/24" ipv4.method manual connection.autoconnect yes
sudo nmcli connection up myusbconnection

on radxa
sudo nmcli connection add type ethernet con-name myusbconnection match.interface-name "enx*" ipv4.addresses "192.168.3.2/24" ipv4.method manual connection.autoconnect yes
sudo nmcli connection up myusbconnection

/etc/default/u-boot
U_BOOT_FDT_OVERLAYS="rk3568-npu-enable.dtbo radxa-zero3-rpi-camera-v2.dtbo rk3588-uart4-m0.dtbo"
sudo u-boot-update
sudo reboot

Unplug HDMI + USB Keyboard Mouse
keep usb/eth
ssh radxa@192.168.3.2

----
----
SAVE SD IMAGE AFTER THIS STEP 4
----
sudo dd if=/dev/sdX bs=4M status=progress | gzip > Radxa-Zero-3-NPU-Ubuntu24_step4.img.gz
Radxa-Zero-3-NPU-Ubuntu24_step4.img.gz (4.8Gb)
----
gunzip -c Radxa-Zero-3-NPU-Ubuntu24_step4.img.gz | sudo dd of=/dev/sdX bs=4M status=progress conv=fsync
----
----


STEP 5
------
/etc/default/u-boot
U_BOOT_FDT_OVERLAYS="rk3568-npu-enable.dtbo radxa-zero3-rpi-camera-v2.dtbo rk3568-uart4-m1.dtbo radxa-zero3-disabled-wireless.dtbo"
sudo u-boot-update
sudo reboot

sudo systemctl set-default multi-user.target
(sudo systemctl set-default graphical.target)

sudo systemctl disable --now cups cups-browsed
sudo systemctl disable --now snapd.service snapd.socket
sudo systemctl disable --now ModemManager bluetooth avahi-daemon

sudo systemctl stop packagekit.service
sudo systemctl mask packagekit.service

-------------------------------------------------------------------------------
gst-launch-1.0 v4l2src device=/dev/video0 io-mode=dmabuf ! video/x-raw,format=I420,width=640,height=480,framerate=30/1 ! mpph265enc ! rtph265pay name=pay0 pt=96 config-interval=-1 mtu=1400 ! udpsink port=5600 host=192.168.3.1

gst-launch-1.0 udpsrc uri=udp://0.0.0.0:5600 ! application/x-rtp, encoding-name=H265, payload=96 ! rtph265depay ! h265parse ! queue ! avdec_h265 !  videoconvert ! autovideosink sync=false

gst-launch-1.0 v4l2src device=/dev/video0 io-mode=dmabuf ! video/x-raw,format=I420,width=1920,height=1080,framerate=30/1 ! mpph265enc rc-mode=vbr bps=3000000 bps-max=3172000  ! rtph265pay name=pay0 pt=96 config-interval=-1 mtu=1400 ! udpsink port=5600 host=192.168.3.1



-------------------------------------------------------------------------------
-------------------------------------------------------------------------------
#sudo systemctl stop wpa_supplicant.service
#sudo systemctl stop NetworkManager

#/etc/sysctl.conf
#net.ipv6.conf.all.disable_ipv6 = 1
#net.ipv6.conf.default.disable_ipv6 = 1
#net.ipv6.conf.lo.disable_ipv6 = 1

-------------------------------------------------------------------------------
-------------------------------------------------------------------------------

STEP 6
------
press maskroom and poweron to mask the emmc

sudo sgdisk -Z /dev/mmcblk0
sudo dd if=/dev/mmcblk1 of=/dev/mmcblk0 bs=1M count=16 conv=fsync
sudo sgdisk -e -d 1 -n 1:32768:0 -t 1:EF00 -A 1:set:2 /dev/mmcblk0
sudo partprobe /dev/mmcblk0 && lsblk /dev/mmcblk0
UUID=$(sudo blkid -s UUID -o value /dev/mmcblk1p1)
sudo mkfs.ext4 -F -U $UUID /dev/mmcblk0p1
sudo mount /dev/mmcblk0p1 /mnt
sudo rsync -aAXHx --info=progress2 --exclude={/dev/*,/proc/*,/sys/*,/run/*,/tmp/*,/mnt/*,/media/*} / /mnt/
sudo umount /mnt && sudo poweroff

sudo rm /etc/machine-id && sudo systemd-machine-id-setup
sudo rm /etc/ssh/ssh_host_* && sudo dpkg-reconfigure openssh-server
sudo hostnamectl set-hostname drone2      # and update /etc/hosts

For FPV, edit /etc/fpv/air.conf so this drone has its own link (--link 1 and the right seed). 
If you skip that, both drones will transmit on the same link. 
The Wi-Fi MAC addresses come from each board's own chip, so those are already different.
