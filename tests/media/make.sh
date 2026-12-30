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
# A colour in each corner: red and green above, blue and white below.
corners="[0][1][2][3]xstack=inputs=4:layout=0_0|w0_0|0_h0|w0_h0,scale=out_color_matrix=bt709:out_range=tv,format=yuv420p,setparams=color_primaries=bt709:color_trc=bt709:colorspace=bt709[v]"
quarters=()
for c in red lime blue white; do quarters+=(-f lavfi -i "color=c=$c:s=160x90:r=30:d=0.1,format=gbrp"); done
run "${quarters[@]}" -filter_complex "$corners" -map "[v]" "${exact[@]}" -c:v libx264 -crf 18 "$out/corners.mp4"
# One column in four is white: shown small, it is a quarter of white's light.
columns="format=yuv420p,geq=lum='if(mod(X,4),16,235)':cb=128:cr=128,setparams=range=tv:color_primaries=bt709:color_trc=bt709:colorspace=bt709"
run -f lavfi -i "color=c=black:s=320x180:r=30:d=0.1,$columns" "${exact[@]}" -c:v libx264 -crf 1 "$out/columns.mp4"
# The same ten colours: their size, the matrix and range they are written with, and what the file says of itself.
ten() {
  local of=()
  for c in red lime blue yellow magenta cyan white gray orange black; do of+=(-f lavfi -i "color=c=$c:s=$2:r=30:d=0.1,format=gbrp"); done
  run "${of[@]}" -filter_complex "concat=n=10:v=1:a=0,scale=out_color_matrix=$3:out_range=$4,format=yuv420p,setparams=$5[v]" -map "[v]" "${exact[@]}" -c:v libx264 -crf 18 "$out/$1.mp4"
}
nothing=color_primaries=unknown:color_trc=unknown:colorspace=unknown
ten bt601 320x180 bt601 tv range=tv:color_primaries=bt709:color_trc=bt709:colorspace=smpte170m
ten full-range 320x180 bt601 pc range=pc:color_primaries=bt709:color_trc=bt709:colorspace=smpte170m
ten unnamed-180 320x180 bt601 tv "range=tv:$nothing"
ten unnamed-720 1280x720 bt709 tv "range=tv:$nothing"
# The same ten in BT.2020's colours and 10 bits, without HDR.
wide=()
for c in red lime blue yellow magenta cyan white gray orange black; do wide+=(-f lavfi -i "color=c=$c:s=320x180:r=30:d=0.1,format=gbrp"); done
join="concat=n=10:v=1:a=0,zscale=tin=iec61966-2-1:pin=bt709:min=gbr:rin=pc:t=iec61966-2-1:p=bt2020:m=bt2020nc:r=tv,format=yuv420p10le,setparams=color_trc=bt2020-10[v]"
run "${wide[@]}" -filter_complex "$join" -map "[v]" "${exact[@]}" -c:v libx265 -tag:v hvc1 -crf 12 \
  -x265-params colorprim=bt2020:transfer=bt2020-10:colormatrix=bt2020nc:info=0:log-level=error "$out/bt2020.mp4"
# As phones film light, in BT.2020's colours and 10 bits: above, sixteen greys from none of the signal to all of it; below, eight colours whose white has 203 nits.
light() {
  local of=() places="" i=0
  for c in white gray red lime blue yellow magenta cyan; do of+=(-f lavfi -i "color=c=$c:s=40x90:r=30:d=0.1,format=gbrp"); places+="${places:+|}$((40 * i++))_0"; done
  local greys="color=c=black:s=320x90:r=30:d=0.1,format=yuv420p10le,geq=lum='64+876*floor(X/20)/15':cb=512:cr=512"
  local colours="[0][1][2][3][4][5][6][7]xstack=inputs=8:layout=$places,zscale=tin=iec61966-2-1:pin=bt709:min=gbr:rin=pc:t=$2:p=bt2020:m=bt2020nc:r=tv:npl=203,format=yuv420p10le"
  local says="range=tv:color_primaries=bt2020:color_trc=$2:colorspace=bt2020nc"
  run "${of[@]}" -filter_complex "$greys,setparams=$says[above];$colours,setparams=$says[below];[above][below]vstack[v]" -map "[v]" "${exact[@]}" -c:v libx265 -tag:v hvc1 -crf 4 \
    -x265-params "colorprim=bt2020:transfer=$2:colormatrix=bt2020nc:info=0:log-level=error" "$out/$1.mp4"
}
light hlg arib-std-b67
light pq smpte2084
run -i "$out/colours.mp4" -c copy "${exact[@]}" -movflags +frag_keyframe+empty_moov "$out/fragments.mp4"
for f in colours.mp4 colours-hevc.mp4 phone.mov; do
  ffprobe -v error -select_streams v -show_entries packet=pts,size,pos,flags -of csv=p=0 "$out/$f" > "$out/$f.csv"
done
