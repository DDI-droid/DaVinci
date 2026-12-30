#!/bin/bash
# How the videos beside this were made, with ffmpeg 6.1: a new colour every tenth of a second, 30 pictures a second.
set -e
out=$1; mkdir -p "$out"
exact=(-fflags +bitexact -flags:v +bitexact -map_metadata -1)
inputs=()
for c in red lime blue yellow magenta cyan white gray orange black; do
  inputs+=(-f lavfi -i "color=c=$c:s=320x180:r=30:d=0.1,format=gbrp")
done
join="concat=n=10:v=1:a=0,scale=out_color_matrix=bt709:out_range=tv,format=yuv420p,setparams=color_primaries=bt709:color_trc=bt709:colorspace=bt709[v]"
run() { ffmpeg -hide_banner -loglevel warning -y "$@"; }
run "${inputs[@]}" -filter_complex "$join" -map "[v]" "${exact[@]}" -c:v libx264 -g 15 -keyint_min 15 -sc_threshold 0 -bf 2 -b_strategy 0 -crf 18 "$out/colours.mp4"
run "${inputs[@]}" -filter_complex "$join" -map "[v]" "${exact[@]}" -c:v libx265 -crf 18 -x265-params keyint=17:min-keyint=17:scenecut=0:bframes=2:b-adapt=0:info=0:log-level=error "$out/colours-hevc.mp4"
# As a phone writes it: on its side, its sound first, its index before the pictures.
run -display_rotation -90 -i "$out/colours-hevc.mp4" -f lavfi -t 1 -i anullsrc=r=44100:cl=mono -map 1:a -map 0:v -c:v copy -tag:v hvc1 -c:a aac "${exact[@]}" -movflags +faststart "$out/phone.mov"
run -i "$out/colours.mp4" -c copy "${exact[@]}" -movflags +frag_keyframe+empty_moov "$out/fragments.mp4"
for f in colours.mp4 colours-hevc.mp4 phone.mov; do
  ffprobe -v error -select_streams v -show_entries packet=pts,size,pos,flags -of csv=p=0 "$out/$f" > "$out/$f.csv"
done
