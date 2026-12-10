/* One 1 MiB XTS data unit per request. The FPGA skcipher driver also
 * resets GHASH and finalizes a tag once per request. */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/if_alg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

enum { BYTES = 1 << 20, RUNS = 32 };

static void fail(const char *msg)
{
    perror(msg);
    exit(1);
}

static void require(int ok, const char *msg)
{
    if (!ok) {
        fprintf(stderr, "%s\n", msg);
        exit(1);
    }
}

static void buffer_size(int fd, int opt, int force)
{
    int wanted = BYTES + 65536, actual = 0;
    socklen_t len = sizeof(actual);
    if (setsockopt(fd, SOL_SOCKET, opt, &wanted, sizeof(wanted)) ||
        getsockopt(fd, SOL_SOCKET, opt, &actual, &len))
        fail("socket buffer");
    if (actual < wanted && setsockopt(fd, SOL_SOCKET, force, &wanted, sizeof(wanted)))
        fail("1 MiB AF_ALG socket buffer (run as root with CAP_NET_ADMIN)");
}

static void crypt_block_stream(int fd, uint32_t op, void *src, void *dst)
{
    struct iovec io = {src, BYTES};
    union {
        struct cmsghdr align;
        char data[CMSG_SPACE(sizeof(op)) + CMSG_SPACE(sizeof(struct af_alg_iv) + 16)];
    } control = {0};
    struct msghdr msg = {.msg_iov = &io, .msg_iovlen = 1,
                         .msg_control = control.data, .msg_controllen = sizeof(control.data)};
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_ALG;
    c->cmsg_type = ALG_SET_OP;
    c->cmsg_len = CMSG_LEN(sizeof(op));
    memcpy(CMSG_DATA(c), &op, sizeof(op));
    c = (struct cmsghdr *)(control.data + CMSG_SPACE(sizeof(op)));
    c->cmsg_level = SOL_ALG;
    c->cmsg_type = ALG_SET_IV;
    c->cmsg_len = CMSG_LEN(sizeof(struct af_alg_iv) + 16);
    ((struct af_alg_iv *)CMSG_DATA(c))->ivlen = 16; /* zero IV */

    ssize_t n = sendmsg(fd, &msg, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (n < 0) fail("sendmsg");
    require(n == BYTES, "Short send: cannot test one 1 MiB request");
    n = recv(fd, dst, BYTES, 0);
    if (n < 0) fail("recv from crypto driver");
    require(n == BYTES, "Short receive: cannot test one 1 MiB request");
}

static void snapshot(const char *path, const char *name)
{
    FILE *in = fopen(path, "r");
    if (!in) fail(path);
    FILE *out = fopen(name, "w");
    if (!out) fail(name);
    char line[512];
    while (fgets(line, sizeof(line), in))
        if (fputs(line, out) == EOF) fail(name);
    if (ferror(in) || fclose(out)) fail("save profile");
    fclose(in);
}

int main(int argc, char **argv)
{
    require(argc == 2, "Usage: stream PROFILE_STATS or stream --host-check");
    int host = strcmp(argv[1], "--host-check") == 0;
    struct sockaddr_alg addr = {.salg_family = AF_ALG, .salg_type = "skcipher"};
    strcpy((char *)addr.salg_name, host ? "xts(aes)" : "xts-aes-fpga");
    int tfm = socket(AF_ALG, SOCK_SEQPACKET, 0);
    if (tfm < 0) fail("socket AF_ALG");
    if (bind(tfm, (struct sockaddr *)&addr, sizeof(addr))) fail("bind skcipher driver");
    unsigned char key[32];
    for (unsigned i = 0; i < sizeof(key); i++) key[i] = i;
    if (setsockopt(tfm, SOL_ALG, ALG_SET_KEY, key, sizeof(key))) fail("set key");
    int fd = accept(tfm, NULL, NULL);
    if (fd < 0) fail("accept");
    buffer_size(fd, SO_SNDBUF, SO_SNDBUFFORCE);
    buffer_size(fd, SO_RCVBUF, SO_RCVBUFFORCE);
    unsigned char *mem = mmap(NULL, 3 * BYTES, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) fail("allocate buffers");
    unsigned char *cipher = mem + BYTES, *output = cipher + BYTES;
    for (unsigned i = 0; i < BYTES; i++) mem[i] = (i * 73) ^ (i >> 8) ^ (i >> 16);
    crypt_block_stream(fd, ALG_OP_ENCRYPT, mem, cipher);
    /* Independent AES-128-XTS reference, key 00..1f, IV zero. */
    const unsigned char first[] = {0xb0,0x8b,0xb1,0x62,0x18,0x04,0x71,0xdc,0x9e,0xda,0x4d,0x0c,0x6a,0xdd,0x53,0x11};
    const unsigned char last[] = {0x57,0xdf,0xcc,0x2a,0x3e,0x60,0xb3,0x8f,0x69,0xeb,0xf3,0x23,0x9f,0xd1,0xf1,0x86};
    require(!memcmp(cipher, first, 16) && !memcmp(cipher + BYTES - 16, last, 16),
            "XTS reference mismatch at first/last block");
    crypt_block_stream(fd, ALG_OP_DECRYPT, cipher, output);
    require(!memcmp(mem, output, BYTES), "Warmup decrypt mismatch");
    if (!host) snapshot(argv[1], "before.txt");
    for (int run = 0; run < RUNS; run++) {
        memset(output, 0xa5, BYTES);
        crypt_block_stream(fd, ALG_OP_DECRYPT, cipher, output);
        require(!memcmp(mem, output, BYTES), "Decrypt mismatch");
    }
    if (!host) snapshot(argv[1], "after.txt");
    puts("XTS reference and 32 full-buffer decrypt comparisons: PASS");
    munmap(mem, 3 * BYTES);
    close(fd);
    close(tfm);
    return 0;
}
