#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include <arpa/inet.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

static int send_bytes(int client, const void *data, size_t length)
{
    const char *next = data;

    while (length) {
        ssize_t sent = send(client, next, length, 0);
        if (sent < 0 && errno == EINTR)
            continue;
        if (sent <= 0)
            return -1;
        next += sent;
        length -= (size_t)sent;
    }
    return 0;
}

static int send_header(int client, const char *status, const char *type, off_t size,
                       const char *etag)
{
    char header[384];
    int length = snprintf(header, sizeof(header),
                          "HTTP/1.1 %s\r\nContent-Type: %s\r\n"
                          "Content-Length: %lld\r\nCache-Control: no-store\r\n"
                          "Connection: close\r\n%s%s%s\r\n",
                          status, type, (long long)size,
                          etag ? "X-Preview-Interval-Ms: 34\r\nETag: " : "",
                          etag ? etag : "", etag ? "\r\n" : "");

    if (length < 0 || (size_t)length >= sizeof(header))
        return -1;
    return send_bytes(client, header, (size_t)length);
}

static int complete_ppm(FILE *file, off_t size)
{
    char line[64], end;
    unsigned width, height;

    if (!fgets(line, sizeof(line), file) || strcmp(line, "P6\n") ||
        !fgets(line, sizeof(line), file) ||
        sscanf(line, "%5u %5u%c", &width, &height, &end) != 3 || end != '\n' ||
        !width || width > 16384 || !height || height > 16384 ||
        !fgets(line, sizeof(line), file) || strcmp(line, "255\n"))
        return 0;
    return size == ftello(file) + (off_t)width * height * 3 &&
           fseeko(file, 0, SEEK_SET) == 0;
}

static void serve_file(int client, const char *path, int frame, const char *validator)
{
    FILE *file = fopen(path, "rb");
    struct stat info;
    char data[32768];
    size_t count;
    const char *type = frame ? "application/octet-stream" : "text/html; charset=utf-8";
    char tag[96];

    if (!file || fstat(fileno(file), &info) < 0 || !S_ISREG(info.st_mode) ||
        (frame && !complete_ppm(file, info.st_size))) {
        send_header(client, "503 Service Unavailable", "text/plain", 0, NULL);
        if (file)
            fclose(file);
        return;
    }
    if (frame) {
        /* QEMU atomically replaces the file. Validate the opened snapshot. */
#ifdef __APPLE__
        const struct timespec updated = info.st_mtimespec;
#else
        const struct timespec updated = info.st_mtim;
#endif
        snprintf(tag, sizeof(tag), "\"%llx-%llx-%llx-%lx-%llx\"",
                 (unsigned long long)info.st_dev, (unsigned long long)info.st_ino,
                 (unsigned long long)updated.tv_sec, (unsigned long)updated.tv_nsec,
                 (unsigned long long)info.st_size);
    }
    if (frame && validator && !strcmp(validator, tag)) {
        /* A 304 has no body. Its Content-Length describes the corresponding 200. */
        send_header(client, "304 Not Modified", type, info.st_size, tag);
    } else if (send_header(client, "200 OK", type, info.st_size, frame ? tag : NULL) == 0) {
        while ((count = fread(data, 1, sizeof(data), file)) != 0) {
            if (send_bytes(client, data, count) < 0)
                break;
        }
    }
    fclose(file);
}

static const char *frame_validator(char *request)
{
    const char name[] = "If-None-Match:";
    char *line = strstr(request, "\r\n") + 2;
    char *end;

    while ((end = strstr(line, "\r\n")) && end != line) {
        if (!strncasecmp(line, name, sizeof(name) - 1)) {
            line += sizeof(name) - 1;
            while (line < end && (*line == ' ' || *line == '\t'))
                line++;
            while (end > line && (end[-1] == ' ' || end[-1] == '\t'))
                end--;
            *end = '\0';
            return line;
        }
        line = end + 2;
    }
    return NULL;
}

static void serve_client(int client, const char *page, const char *frame)
{
    const struct timeval timeout = { .tv_sec = 2 };
    char request[8192];
    size_t used = 0;

    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    while (used < sizeof(request) - 1) {
        ssize_t count = recv(client, request + used, sizeof(request) - 1 - used, 0);
        if (count <= 0)
            return;
        used += (size_t)count;
        request[used] = '\0';
        if (!strstr(request, "\r\n\r\n"))
            continue;

        if (!strncmp(request, "GET / HTTP/1.", sizeof("GET / HTTP/1.") - 1))
            serve_file(client, page, 0, NULL);
        else if (!strncmp(request, "GET /frame HTTP/1.", sizeof("GET /frame HTTP/1.") - 1))
            serve_file(client, frame, 1, frame_validator(request));
        else
            send_header(client, "404 Not Found", "text/plain", 0, NULL);
        return;
    }
    send_header(client, "431 Request Header Fields Too Large", "text/plain", 0, NULL);
}

int main(int argc, char **argv)
{
    const struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_port = htons(8796),
        .sin_addr = { .s_addr = inet_addr("127.0.0.1") },
    };
    const int reuse = 1;

    if (argc != 3) {
        fprintf(stderr, "usage: %s preview.html preview.ppm\n", argv[0]);
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    int server = socket(AF_INET, SOCK_STREAM, 0);
    if (server < 0 ||
        setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0 ||
        bind(server, (const struct sockaddr *)&address, sizeof(address)) < 0 ||
        listen(server, 8) < 0) {
        perror("preview listener");
        return 1;
    }
    puts("Open http://127.0.0.1:8796/ in the Quest browser");
    fflush(stdout);
    for (;;) {
        int client = accept(server, NULL, NULL);
        if (client < 0) {
            if (errno == EINTR)
                continue;
            perror("preview accept");
            return 1;
        }
        serve_client(client, argv[1], argv[2]);
        close(client);
    }
}
