/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../host/share.c"
#include <assert.h>

void hv_net_add_hostfwd(int host_port, int guest_port) {
    (void)host_port;
    (void)guest_port;
}

static char response[32768];
static int coordinated, written;

static int coordinate(const char *src, const char *dst, int writing,
                      HvShareOperation operation, void *opaque) {
    assert(src && src[0] == '/');
    if (dst) assert(dst[0] == '/');
    coordinated++;
    written += writing;
    return operation(opaque);
}

static void request(const char *http, int expected) {
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    assert(send_all(pair[0], http, strlen(http)) == 0);
    assert(shutdown(pair[0], SHUT_WR) == 0);
    Conn *c = calloc(1, sizeof *c);
    assert(c);
    c->fd = pair[1];
    connection(c);
    size_t n = 0;
    ssize_t got;
    while ((got = read(pair[0], response + n, sizeof response - n - 1)) > 0) n += (size_t)got;
    close(pair[0]);
    response[n] = 0;
    char status[32];
    snprintf(status, sizeof status, "HTTP/1.1 %d ", expected);
    if (strncmp(response, status, strlen(status))) fprintf(stderr, "%s\n%s\n", http, response);
    assert(!strncmp(response, status, strlen(status)));
}

static void create_file(const char *folder, const char *name, const char *data) {
    char path[PATH_MAX];
    assert(snprintf(path, sizeof path, "%s/%s", folder, name) < (int)sizeof path);
    FILE *file = fopen(path, "wb");
    assert(file && fwrite(data, 1, strlen(data), file) == strlen(data));
    assert(fclose(file) == 0);
}

#define EXT HV_SHARE_EXTERNAL_PATH

int main(void) {
    char shared[] = "/tmp/winios-shared-XXXXXX";
    char external[] = "/tmp/winios-external-XXXXXX";
    assert(mkdtemp(shared) && mkdtemp(external));
    assert(realpath(shared, root));
    assert(hv_share_set_external_folder(external, coordinate) == 0);
    assert(hv_share_external_available() == 1);
    create_file(shared, "original.txt", "shared");
    create_file(external, "notes & data.txt", "external");
    create_file(external, HV_SHARE_EXTERNAL_IMAGE, "disk");
    char linkpath[PATH_MAX];
    assert(snprintf(linkpath, sizeof linkpath, "%s/link", external) < (int)sizeof linkpath);
    assert(symlink(shared, linkpath) == 0);

    request("GET /original.txt HTTP/1.1\r\n\r\n", 200);
    assert(strstr(response, "\r\n\r\nshared") && coordinated == 0);
    request("GET " EXT "/ HTTP/1.1\r\n\r\n", 200);
    assert(strstr(response, "notes &amp; data.txt") && !strstr(response, HV_SHARE_EXTERNAL_IMAGE));
    request("PROPFIND " EXT "/ HTTP/1.1\r\nDepth: 1\r\n\r\n", 207);
    assert(!strstr(response, HV_SHARE_EXTERNAL_IMAGE));
    request("GET " EXT "/notes%20%26%20data.txt HTTP/1.1\r\nRange: bytes=1-3\r\n\r\n", 206);
    assert(strstr(response, "\r\n\r\nxte"));
    request("GET " EXT "/notes%20%26%20data.txt HTTP/1.1\r\nRange: bytes=5-2\r\n\r\n", 416);
    request("GET " EXT "/link/original.txt HTTP/1.1\r\n\r\n", 403);
    request("GET " EXT "/" HV_SHARE_EXTERNAL_IMAGE " HTTP/1.1\r\n\r\n", 403);
    request("DELETE " EXT "/ HTTP/1.1\r\n\r\n", 403);
    request("MKCOL " EXT "/folder HTTP/1.1\r\n\r\n", 201);
    request("PUT " EXT "/folder/test.txt HTTP/1.1\r\nContent-Length: 5\r\n\r\nhello", 201);
    request("COPY " EXT "/folder/test.txt HTTP/1.1\r\nDestination: " EXT "/copy.txt\r\n\r\n", 201);
    request("MOVE " EXT "/copy.txt HTTP/1.1\r\nDestination: " EXT "/moved.txt\r\n\r\n", 201);
    request("GET " EXT "/moved.txt HTTP/1.1\r\n\r\n", 200);
    assert(strstr(response, "\r\n\r\nhello") && written >= 4);
    request("MOVE " EXT "/moved.txt HTTP/1.1\r\nDestination: /original.txt\r\n\r\n", 403);
    request("GET /original.txt HTTP/1.1\r\n\r\n", 200);
    assert(strstr(response, "\r\n\r\nshared"));

    /* A folder at the same path after removal must not inherit access. */
    char old[PATH_MAX];
    assert(snprintf(old, sizeof old, "%s-old", external) < (int)sizeof old);
    assert(rename(external, old) == 0 && mkdir(external, 0700) == 0);
    assert(hv_share_external_available() == 0);
    request("GET " EXT "/ HTTP/1.1\r\n\r\n", 503);
    assert(hv_share_set_external_folder(NULL, NULL) == 0);
    assert(removefile(shared, NULL, REMOVEFILE_RECURSIVE) == 0);
    assert(removefile(external, NULL, REMOVEFILE_RECURSIVE) == 0);
    assert(removefile(old, NULL, REMOVEFILE_RECURSIVE) == 0);
    puts("PASS: external file reads, uploads, range requests, WebDAV, isolation and reconnect");
}
