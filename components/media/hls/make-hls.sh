#!/bin/bash
# make-hls.sh: the sounds of avplaytest's cases 9-11, made from ../avplaytest.m4a (-53 dBFS, no gain applied) with ffmpeg:
#   hls-aac/   HLS VOD: index.m3u8 and seg0.ts.. (AAC 64k in MPEG-TS, 2 s each)
#   hls-mp3/   HLS VOD: index.m3u8 and seg0.mp3.. (packed MP3 64k, 2 s each; the hls muxer writes only TS or fMP4, so segment does this)
#   tone.mp3   progressive MP3 64k of the whole 6 s
# The outputs are checked in (about 110 KB); run this to regenerate them. darwin/userland/root26-darwin.sh copies them to
# /hakios/share/avplaytest/ (served by avplaytest's HTTP server at 127.0.0.1).
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
SRC="$HERE/../avplaytest.m4a"
FF="ffmpeg -hide_banner -loglevel error -y -i $SRC"

rm -rf "$HERE/hls-aac" "$HERE/hls-mp3" "$HERE/tone.mp3"
mkdir -p "$HERE/hls-aac" "$HERE/hls-mp3"

(cd "$HERE/hls-aac" && $FF -c:a aac -b:a 64k -f hls -hls_time 2 -hls_playlist_type vod -hls_segment_filename 'seg%d.ts' index.m3u8)

(cd "$HERE/hls-mp3" && $FF -vn -c:a libmp3lame -b:a 64k -f segment -segment_time 2 -segment_format mp3 \
	-segment_list index.m3u8 -segment_list_type m3u8 -segment_list_flags cache -segment_list_size 0 'seg%d.mp3')

$FF -vn -c:a libmp3lame -b:a 64k -f mp3 "$HERE/tone.mp3"
