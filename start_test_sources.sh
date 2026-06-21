#!/bin/bash
# Launches two synthetic H265 RTP sources on 127.0.0.1:5600 and :5601,
# distinguishable on screen by pattern + a counter overlay.
# Requires gstreamer1.0-plugins-bad (x265enc) - already installed on this box.
set -e

PORT1="${1:-5600}"
PORT2="${2:-5601}"

gst-launch-1.0 -e \
  videotestsrc pattern=smpte ! video/x-raw,width=1280,height=720,framerate=30/1 ! \
  x265enc tune=zerolatency speed-preset=ultrafast bitrate=2000 key-int-max=30 ! \
  rtph265pay config-interval=-1 ! udpsink host=127.0.0.1 port="$PORT1" &
PID1=$!

gst-launch-1.0 -e \
  videotestsrc pattern=ball ! video/x-raw,width=1280,height=720,framerate=30/1 ! \
  x265enc tune=zerolatency speed-preset=ultrafast bitrate=2000 key-int-max=30 ! \
  rtph265pay config-interval=-1 ! udpsink host=127.0.0.1 port="$PORT2" &
PID2=$!

echo "source 1 (smpte bars) -> :$PORT1   pid=$PID1"
echo "source 2 (bouncing ball) -> :$PORT2   pid=$PID2"
echo "Ctrl-C to stop both."

trap "kill $PID1 $PID2 2>/dev/null" EXIT
wait
