# dcdocker

Docker-terminaalikäyttöliittymä C11:llä. Ainoa riippuvuus on libc: ei ncursesia,
ei JSON- tai HTTP-kirjastoa eikä `docker`-komentoa.

    make            # dcdocker
    make static     # dcdocker-static, yksi tiedosto ilman jaettuja kirjastoja
    make test       # testit (python3, tmux ja gcc:n sanitizerit), ei vaadi Dockeria
    make test-real  # testit oikeaa, tyhjää Docker-demonia vasten
    sudo make install

Käynnistys: `./dcdocker` tai `./dcdocker -H /polku/docker.sock`. Näppäimet näkee `?`:llä.

| Tiedosto | Sisältö |
|---|---|
| `src/main.c` | paneelit, näkymät, toiminnot, shell, pääsilmukka |
| `src/term.c` | raakatila, piirto, ANSI-värit, näppäimet ja hiiri |
| `src/docker.c` | HTTP/1.1-asiakas Unix-socketin yli |
| `src/util.c` | puskurit ja JSON-jäsennin |

Rajoitukset: vain Unix-socket (ei TCP/TLS/SSH), terminaalin oletetaan olevan
UTF-8, ja Compose-projekteille on vain start/stop/restart (ei up/down).

Kokeilu ilman Dockeria:

    python3 tests/mock_docker.py /tmp/mock.sock &
    ./dcdocker -H /tmp/mock.sock
