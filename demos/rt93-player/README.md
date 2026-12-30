# RT // 93 console player

Browses and plays the 48 songs of RT // 93 on the Pentium III-S + GeForce2 MX 400 + Sound Blaster
Audigy: `librt93` makes the sound, `libcelsius` the picture (640x480x32, vsync), keys come from
`/dev/input` and from the terminal.

    make                                   # native, with made-up songs and no sound
    make CROSS=1                           # rt93-player-p3, static, audited for SSE2
    make CROSS=1 RT93_LIB=/path/librt93.a  # with another library than ../GitHub/tracker's
    make CROSS=1 check                     # and run it under qemu-i386 -cpu pentium3 --validate

On the machine, at its keyboard or from elsewhere (`-t`, or keys only arrive with Enter):

    ssh -t root@p3 rt93-player [--song max-q]

| key | |
|---|---|
| up down, pgup pgdn, home end | browse |
| enter, space | play, pause |
| `[` `]` | previous, next song |
| `,` `.` | previous, next pattern |
| `+` `-` | volume |
| `1`-`9` | mute a track |
| left right, then `m` `s` | pick any track; mute, solo it |
| `l` | loop: as written, song, pattern, once. A song that ends is followed by the next |
| `q`, esc, ctrl-c | quit |

`--help` has the options. `--dump file.png --frames N` writes the last of N frames and needs
neither monitor nor keyboard; the `sw` backend always works like that. The song goes on in real
time however slow the frames are.

While it has the monitor it also has the keyboards to itself (`EVIOCGRAB`), or the console behind
the picture would get every key too. That includes Ctrl-Alt-Del and SysRq; from another terminal
`killall rt93-player` ends it as cleanly as `q` does: the Audigy's DSP, the VGA console and the
terminal are put back on every way out but a crash or `kill -9`.

- `src/ui.c` the screen, `src/gfx.c` quads and text, `src/input.c` keys, `src/main.c` the rest
- `src/fonts.h` the public-domain VGA font and RT // 93's own TrackerPixel
- `src/mock_rt93.c` stands in for librt93 natively
