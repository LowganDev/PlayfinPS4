# Test media

Generated, no third-party content.

- `clip.mp4`: 4 s, 320x180, 25 fps H.264 colour pattern (FFmpeg `testsrc2`) with a 440 Hz AAC tone:

      ffmpeg -f lavfi -i testsrc2=size=320x180:rate=25 -f lavfi -i sine=frequency=440:sample_rate=48000 -t 4 \
          -c:v libx264 -pix_fmt yuv420p -g 25 -c:a aac -b:a 64k -movflags +faststart clip.mp4

- `clip.ts`: the same clip in MPEG-TS, the segment of the fake server's HLS playlists:

      ffmpeg -i clip.mp4 -c copy -bsf:v h264_mp4toannexb -f mpegts clip.ts

- `long.mp4`: 30 s, 320x180, 10 fps, an orange square crossing a blue ground, with sound: a film long enough to be cut on
  the way. `long.ts` and `long.m3u8`: the same as a transcode gives it, 15 segments of 2 s (parts of one file):

      ffmpeg -f lavfi -i "color=navy:s=320x180:r=10[sea];color=orange:s=40x40:r=10[boat];\
          [sea][boat]overlay=x='mod(t*40,280)':y=30" -f lavfi -i sine=frequency=440:sample_rate=48000 -t 30 \
          -c:v libx264 -pix_fmt yuv420p -g 10 -bf 0 -crf 30 -c:a aac -b:a 16k -ac 1 -movflags +faststart long.mp4
      ffmpeg -i long.mp4 -c copy -bsf:v h264_mp4toannexb -f hls -hls_time 2 -hls_playlist_type vod \
          -hls_flags single_file -hls_segment_filename long.ts long.m3u8

- `square.mp4`: 2 s, 270x270, 25 fps H.264 colour pattern, no sound: a picture whose rows (1080 bytes) are not on
  64 bytes, as mpv's software output wants them:

      ffmpeg -f lavfi -i testsrc2=size=270x270:rate=25 -t 2 -c:v libx264 -pix_fmt yuv420p square.mp4

- `narrow.mp4`: 1 s, 152x100, the same pattern: rows (608 bytes) on 32 bytes but not on 64, which swscale overruns:

      ffmpeg -f lavfi -i testsrc2=size=152x100:rate=25 -t 1 -c:v libx264 -pix_fmt yuv420p narrow.mp4

- `turned90.mp4`, `turned180.mp4`, `turned270.mp4`: 1 s, stored turned, with the degrees to turn them clockwise in the
  file, as a phone does. Upright, 72x128: red and green over blue and white. For 90 (180: `hflip,vflip`, 270:
  `transpose=clock`):

      ffmpeg -f lavfi -i "color=red:s=72x128:r=10:d=1,format=rgb24,drawbox=x=36:y=0:w=36:h=64:color=lime:t=fill,\
          drawbox=x=0:y=64:w=36:h=64:color=blue:t=fill,drawbox=x=36:y=64:w=36:h=64:color=white:t=fill" \
          -vf transpose=cclock,scale=out_color_matrix=bt709:out_range=tv -c:v libx264 -pix_fmt yuv420p \
          -colorspace bt709 -color_primaries bt709 -color_trc bt709 -color_range tv stored.mp4
      ffmpeg -display_rotation -90 -i stored.mp4 -c copy turned90.mp4

- `second_plain.mp4`, `second_turned.mp4`: the picture of `turned90.mp4` twice in a file, the second one the default: the
  first is to be turned in one, the second in the other:

      ffmpeg -display_rotation -90 -i stored.mp4 -i stored.mp4 -map 0:v -map 1:v -c copy -disposition:v:0 0 \
          -disposition:v:1 default second_plain.mp4
      ffmpeg -i stored.mp4 -display_rotation -90 -i stored.mp4 -map 0:v -map 1:v -c copy -disposition:v:0 0 \
          -disposition:v:1 default second_turned.mp4

- `one.vtt`: one WebVTT cue ("Bonjour", 0-3 s).
- `tone.mp3`: 1.5 s stereo 440 Hz tone, the music tests' track:

      ffmpeg -f lavfi -i sine=frequency=440:duration=1.5:sample_rate=44100 -ac 2 -c:a libmp3lame -b:a 64k \
          -metadata title=tone tone.mp3
