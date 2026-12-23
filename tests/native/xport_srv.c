/* Native server of the independent reproduction of D-005 (PE<->native transport).
 *   xport_srv <dir>   writes <dir>/port and <dir>/shm (name of the /dev/shm file)
 * Protocol (TCP 127.0.0.1, TCP_NODELAY), 8-byte messages {char op; pad; uint32 i} :
 *   'P' i : ping → echo
 *   'N' i : native fills the whole 1080p BGRA frame with pattern(i), then replies
 *   'W' i : the PE filled the frame with pattern(i); native checks everything, replies 'K' or 'X'
 *   'Q'   : end. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#define FSZ (1920u * 1080u * 4u)
static uint32_t pat(uint32_t i, uint32_t k) { return (i * 2654435761u) ^ (k * 40503u); }
int main(int argc, char **argv) {
    if (argc < 2) return 2;
    char p[512], shm_path[512], name[64];
    int fd = -1, s = -1, k = -1, rc = 1;
    int shm_created = 0;
    uint32_t *m = MAP_FAILED;

    snprintf(name, sizeof name, "plh-critique-xport-%d", getpid());
    snprintf(shm_path, sizeof shm_path, "/dev/shm/%s", name);
    fd = open(shm_path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) { perror("shm open"); goto out; }
    shm_created = 1;
    if (ftruncate(fd, FSZ) != 0) { perror("shm ftruncate"); goto out; }
    m = mmap(NULL, FSZ, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) { perror("mmap"); goto out; }

    s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) { perror("socket"); goto out; }
    int one = 1;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t al = sizeof a;
    if (bind(s, (void *)&a, sizeof a) || listen(s, 1) || getsockname(s, (void *)&a, &al)) {
        perror("tcp");
        goto out;
    }

    int pl = snprintf(p, sizeof p, "%s/shm", argv[1]);
    if (pl < 0 || (size_t)pl >= sizeof p) goto out;
    FILE *f = fopen(p, "w");
    if (!f) { perror("fopen shm"); goto out; }
    fprintf(f, "%s", name);
    if (fclose(f) != 0) { perror("fclose shm"); goto out; }

    pl = snprintf(p, sizeof p, "%s/port", argv[1]);
    if (pl < 0 || (size_t)pl >= sizeof p) goto out;
    f = fopen(p, "w");
    if (!f) { perror("fopen port"); goto out; }
    fprintf(f, "%d", ntohs(a.sin_port));
    if (fclose(f) != 0) { perror("fclose port"); goto out; }

    k = accept(s, NULL, NULL);
    if (k < 0) { perror("accept"); goto out; }
    setsockopt(k, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    unsigned char b[8]; int nbad = 0, nw = 0, nn = 0;
    while (recv(k, b, 8, MSG_WAITALL) == 8 && b[0] != 'Q') {
        uint32_t i; memcpy(&i, b + 4, 4);
        if (b[0] == 'N') { for (uint32_t x = 0; x < FSZ / 4; x++) m[x] = pat(i, x); nn++; }
        if (b[0] == 'W') { int ok = 1; for (uint32_t x = 0; x < FSZ / 4; x++) if (m[x] != pat(i, x)) { ok = 0; break; }
                           b[0] = ok ? 'K' : 'X'; nbad += !ok; nw++; }
        if (send(k, b, 8, MSG_NOSIGNAL) != 8) break;
    }
    printf("srv native->PE=%d PE->native=%d PE->native_corrupted=%d\n", nn, nw, nbad);
    rc = nbad ? 1 : 0;
out:
    if (k >= 0) close(k);
    if (s >= 0) close(s);
    if (m != MAP_FAILED) munmap(m, FSZ);
    if (fd >= 0) close(fd);
    if (shm_created) unlink(shm_path);
    return rc;
}
