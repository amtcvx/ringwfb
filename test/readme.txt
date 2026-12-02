


ultrascan_fast_video_in.cpp
=> swith to best freq

ultrascan_fast_video_out.cpp
=> track




/*****************************************************************************/

link.cpp
jammer.cpp

/*****************************************************************************/
master
sudo socat TUN:10.0.0.1/24,tun-name=tun0,iff-no-pi,up UDP4-DATAGRAM:127.0.0.1:5602,bind=127.0.0.1:5603

slave
sudo socat TUN:10.0.0.2/24,tun-name=tun0,iff-no-pi,up UDP4-DATAGRAM:127.0.0.1:5602,bind=127.0.0.1:5603

sudo ip link set dev tun0 mtu 1350
ping -i 0.05 10.0.0.2
ssh ppr@10.0.0.2


/*****************************************************************************/
gst-launch-1.0 -v videotestsrc is-live=true pattern=ball ! \
  video/x-raw,width=640,height=480,framerate=30/1 ! \

gst-launch-1.0 v4l2src device=/dev/video0 ! \
  video/x-raw,format=YUY2,width=640,height=480,framerate=30/1 ! \

  videoconvert ! video/x-raw,format=I420 ! \
  x265enc tune=zerolatency bitrate=2000 speed-preset=ultrafast key-int-max=30 \
    option-string=\"keyint=30:repeat-headers=1:bframes=0:scenecut=0:vbv-maxrate=2000:vbv-bufsize=500\" ! \
  rtph265pay config-interval=1 mtu=1350 aggregate-mode=zero-latency ! \
  udpsink host=127.0.0.1 port=5600 sync=false



gst-launch-1.0 udpsrc uri=udp://127.0.0.1:5601 \
    caps=\"application/x-rtp,media=video,clock-rate=90000,encoding-name=H265,payload=96\" ! \
  rtpjitterbuffer latency=50 ! \
  rtph265depay ! h265parse ! avdec_h265 ! \
  videoconvert ! \

  autovideosink sync=false

  fpsdisplaysink text-overlay=true sync=false
