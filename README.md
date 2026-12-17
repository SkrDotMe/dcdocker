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

The usage panel at the bottom right ranks the running containers by CPU or memory
use. The numbers are absolute (100% is one full CPU, as in `docker stats`), and
the bars compare the containers with each other. Memory turns red above 90% of
the container's limit. Press `m` to change the order or to hide the panel, and
click a row to select that container. It needs a window of about 75x23 or more.

Limitations: Unix sockets only (no TCP, TLS or SSH), the terminal is assumed to
be UTF-8, and Compose projects can only be started, stopped and restarted (no
up/down).

To try it without Docker:

    python3 tests/mock_docker.py /tmp/mock.sock &
    ./dcdocker -H /tmp/mock.sock
