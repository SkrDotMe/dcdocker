# dcdocker

A Docker terminal UI written in C11. The only dependency is libc: no ncurses, no
JSON or HTTP library, and no `docker` command needed.

![Container list, coloured logs and the usage panel](docs/logs.png)

![CPU and memory graphs of one container](docs/stats.png)

    make            # dcdocker
    make static     # dcdocker-static, a single file without shared libraries
    make test       # tests (python3, tmux and gcc sanitizers), Docker not needed
    make test-real  # tests against a real, empty Docker daemon
    sudo make install

Run `./dcdocker` or `./dcdocker -H /path/to/docker.sock`. Press `?` for the keys.

| File | Contents |
|---|---|
| `src/main.c` | panels, views, actions, shell, main loop |
| `src/term.c` | raw mode, drawing, ANSI colours, keys and mouse |
| `src/docker.c` | HTTP/1.1 client over a Unix socket |
| `src/usage.c` | usage panel: CPU and memory of all running containers |
| `src/util.c` | buffers and JSON parser |
| `src/dckit.h` | themes and settings common to the dc programs (a copy) |

The usage panel at the bottom right ranks the running containers by CPU or memory
use. The numbers are absolute (100% is one full CPU, as in `docker stats`), and
the bars compare the containers with each other. Memory turns red above 90% of
the container's limit. Press `m` to change the order or to hide the panel, and
click a row to select that container. It needs a window of about 75x23 or more.

### Optional: libraries for testing

**You can skip this.** Building with `make`, installing and using dcdocker do not need it.
Only `make test`, `make test-real` and `make debug` use AddressSanitizer and
UndefinedBehaviorSanitizer, which look for memory errors. If the linker then says
`cannot find libasan.so`, install them:

| System | Command |
|---|---|
| Fedora, RHEL, Rocky, Alma | `sudo dnf install libasan libubsan` |
| Debian, Ubuntu | `sudo apt install build-essential`, which has them |

## Themes

| Theme | |
|---|---|
| `default` | the original look, in the 16 colors of your terminal |
| `midnight` | dark blue with clear colors |
| `nord`, `gruvbox`, `dracula`, `solarized`, `tokyo-night`, `catppuccin`, `rose-pine` | the well-known palettes |
| `ember` | glowing reds and yellows |
| `paper`, `snow` | light: warm and cool |
| `green`, `amber` | old monitors |
| `contrast` | strong colors on black, the easiest to read |
| `colorblind` | nothing depends on telling red from green |
| `mono` | grays only |
| `terminal` | the 16 colors and the background of your terminal |
| `aurora`, `forest`, `candy`, `lagoon`, `neon`, `fjord`, `harvest` | more colorful ones |
| `slate`, `teletext` | calm grays; bright colors on black, like on an old TV |

Press `t` and go through them with the arrow keys. `Enter` keeps the one on the
screen, `Esc` brings the old one back. It is saved in
`~/.config/dcdocker/config`; `--theme nord` chooses one for one time. The colors in
the output of containers follow the theme too. A terminal with only 16 colors
always has the original look, and `NO_COLOR` turns colors off.

### Settings shared by the dc programs

This is optional. If you make the file `~/.config/dc/config`, all dc programs that
know it take their theme from there, and choosing one in any of them changes it for
all:

```ini
theme = nord
background = theme   # or terminal: leave the background alone
color = auto         # or none, 16, 256, true
mouse = yes
```

A theme on the command line or in the configuration file of dcdocker goes before
it. Your own themes can be in `~/.config/dc/themes/NAME.theme`, with lines such as
`background = #101418`; the names of the colors are in `dckit.h`.

## Limitations

Unix sockets only (no TCP, TLS or SSH), the terminal is assumed to
be UTF-8, and Compose projects can only be started, stopped and restarted (no
up/down).

## Trying it without Docker

    python3 tests/mock_docker.py /tmp/mock.sock &
    ./dcdocker -H /tmp/mock.sock
