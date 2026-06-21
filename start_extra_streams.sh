#!/bin/bash
# Launches 3 more synthetic sources for testing >2 streams, on ports that
# don't collide with the real air-unit feeds (5600/5601, forwarded live by
# wfb_rx — do NOT reuse those ports here).
#   :6602 h265   (smpte bars)
#   :6603 h265   (snow noise)
#   :6604 h264   (via openh264enc — x264enc isn't installed on this box)
set -e

PORT_H265_1="${1:-6602}"
PORT_H265_2="${2:-6603}"
PORT_H264_1="${3:-6604}"

gst-launch-1.0 -e \
  videotestsrc pattern=smpte ! video/x-raw,width=1280,height=720,framerate=30/1 ! \
  x265enc tune=zerolatency speed-preset=ultrafast bitrate=2000 key-int-max=30 ! \
  rtph265pay config-interval=-1 ! udpsink host=127.0.0.1 port="$PORT_H265_1" &
PID1=$!

gst-launch-1.0 -e \
  videotestsrc pattern=snow ! video/x-raw,width=960,height=540,framerate=30/1 ! \
  x265enc tune=zerolatency speed-preset=ultrafast bitrate=2000 key-int-max=30 ! \
  rtph265pay config-interval=-1 ! udpsink host=127.0.0.1 port="$PORT_H265_2" &
PID2=$!

gst-launch-1.0 -e \
  videotestsrc pattern=ball ! video/x-raw,width=854,height=480,framerate=30/1 ! \
  openh264enc bitrate=2000000 gop-size=30 ! \
  rtph264pay config-interval=-1 ! udpsink host=127.0.0.1 port="$PORT_H264_1" &
PID3=$!

echo "source A (smpte bars, h265) -> :$PORT_H265_1   pid=$PID1"
echo "source B (snow, h265)       -> :$PORT_H265_2   pid=$PID2"
echo "source C (ball, h264)       -> :$PORT_H264_1   pid=$PID3"
echo "Ctrl-C to stop all three."

trap "kill $PID1 $PID2 $PID3 2>/dev/null" EXIT
wait
