/* SRT test sender for qpsrtsrc protocol unit test.
 * Listens on 127.0.0.1:<port>, accepts one SRT caller and
 * streams an MPEG-TS file in 1316-byte messages paced at
 * a fixed bitrate, looping the file.
 * Usage: qp-srt-test-sender <ts-file> <port> <mbps> [passphrase]
 * This is a test tool only; it is not part of the pack.
 * ASCII only. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <time.h>
#include <srt/srt.h>

static double
now_sec (void)
{
    struct timespec ts;
    clock_gettime (CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

int
main (int argc, char **argv)
{
    const char *path;
    int port;
    double mbps;
    const char *passphrase = NULL;
    FILE *f;
    unsigned char *data;
    long size;
    SRTSOCKET lsock, sock;
    struct sockaddr_in addr;
    int transtype = SRTT_LIVE;
    int latency = 200;
    double start, sent_bytes = 0;
    long pos = 0;
    if (argc < 4) {
        fprintf (stderr,
            "usage: %s <ts-file> <port> <mbps> [passphrase]\n",
            argv[0]);
        return 2;
    }
    path = argv[1];
    port = atoi (argv[2]);
    mbps = atof (argv[3]);
    if (argc > 4)
        passphrase = argv[4];
    f = fopen (path, "rb");
    if (!f) {
        perror ("fopen");
        return 1;
    }
    fseek (f, 0, SEEK_END);
    size = ftell (f);
    fseek (f, 0, SEEK_SET);
    data = malloc (size);
    if (fread (data, 1, size, f) != (size_t) size)
        return 1;
    fclose (f);
    srt_startup ();
    lsock = srt_create_socket ();
    srt_setsockopt (lsock, 0, SRTO_TRANSTYPE, &transtype,
        sizeof (transtype));
    srt_setsockopt (lsock, 0, SRTO_RCVLATENCY, &latency,
        sizeof (latency));
    srt_setsockopt (lsock, 0, SRTO_PEERLATENCY, &latency,
        sizeof (latency));
    if (passphrase)
        srt_setsockopt (lsock, 0, SRTO_PASSPHRASE, passphrase,
            (int) strlen (passphrase));
    memset (&addr, 0, sizeof (addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons ((unsigned short) port);
    addr.sin_addr.s_addr = inet_addr ("127.0.0.1");
    if (srt_bind (lsock, (struct sockaddr *) &addr,
            sizeof (addr)) == SRT_ERROR ||
        srt_listen (lsock, 1) == SRT_ERROR) {
        fprintf (stderr, "bind/listen: %s\n",
            srt_getlasterror_str ());
        return 1;
    }
    fprintf (stderr, "listening on 127.0.0.1:%d\n", port);
    fflush (stderr);
    {
        struct sockaddr_in peer;
        int plen = sizeof (peer);
        sock = srt_accept (lsock, (struct sockaddr *) &peer,
            &plen);
    }
    if (sock == SRT_INVALID_SOCK) {
        fprintf (stderr, "accept: %s\n",
            srt_getlasterror_str ());
        return 1;
    }
    fprintf (stderr, "caller connected, streaming %ld bytes "
        "at %.2f Mbps\n", size, mbps);
    fflush (stderr);
    start = now_sec ();
    for (;;) {
        unsigned char buf[1316];
        int n = 1316, i;
        double target, elapsed;
        for (i = 0; i < n; i++) {
            buf[i] = data[pos];
            pos = (pos + 1) % size;
        }
        if (srt_sendmsg (sock, (char *) buf, n, -1, 1) ==
            SRT_ERROR) {
            fprintf (stderr, "send: %s\n",
                srt_getlasterror_str ());
            break;
        }
        sent_bytes += n;
        target = sent_bytes * 8.0 / (mbps * 1e6);
        elapsed = now_sec () - start;
        if (target > elapsed)
            usleep ((unsigned) ((target - elapsed) * 1e6));
    }
    srt_close (sock);
    srt_close (lsock);
    srt_cleanup ();
    return 0;
}
