/* darkhttpd - a simple, single-threaded, static content webserver.
 * https://unix4lyfe.org/darkhttpd/
 * Copyright (c) 2003-2025 Emil Mikulic <emikulic@gmail.com>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the
 * above copyright notice and this permission notice appear in all
 * copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL
 * WARRANTIES WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED
 * WARRANTIES OF MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE
 * AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL
 * DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR
 * PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER
 * TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 */

#ifndef DEBUG
# define NDEBUG
static const int debug = 0;
#else
static const int debug = 1;
#endif

#define _GNU_SOURCE /* for strsignal() and vasprintf() */
#ifdef __linux
# define _FILE_OFFSET_BITS 64 /* stat() files bigger than 2GB */
# include <sys/sendfile.h>
#endif

#ifdef __sun__
# include <sys/sendfile.h>
#endif

#include <sys/time.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <assert.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#if defined(__has_feature)
# if __has_feature(memory_sanitizer)
#  include <sanitizer/msan_interface.h>
# endif
#endif

#ifdef __sun__
# ifndef INADDR_NONE
#  define INADDR_NONE -1
# endif
#endif

#ifndef __printflike
# ifdef __GNUC__
/* [->] borrowed from FreeBSD's src/sys/sys/cdefs.h,v 1.102.2.2.2.1 */
#  define __printflike(fmtarg, firstvararg) \
             __attribute__((__format__(__printf__, fmtarg, firstvararg)))
/* [<-] */
# else
#  define __printflike(fmtarg, firstvararg)
# endif
#endif

#if defined(__GNUC__) || defined(__INTEL_COMPILER)
# define unused __attribute__((__unused__))
#else
# define unused
#endif

/* [->] borrowed from FreeBSD's src/sys/sys/systm.h,v 1.276.2.7.4.1 */
#ifndef CTASSERT                /* Allow lint to override */
# define CTASSERT(x)             _CTASSERT(x, __LINE__)
# define _CTASSERT(x, y)         __CTASSERT(x, y)
# define __CTASSERT(x, y)        typedef char __assert ## y[(x) ? 1 : -1]
#endif
/* [<-] */

CTASSERT(sizeof(unsigned long long) >= sizeof(off_t));
#define llu(x) ((unsigned long long)(x))

#if defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__linux)
# include <err.h>
#else
/* err - prints "error: format: strerror(errno)" to stderr and exit()s with
 * the given code.
 */
static void err(const int code, const char *format, ...) __printflike(2, 3);
static void err(const int code, const char *format, ...) {
    va_list va;

    va_start(va, format);
    fprintf(stderr, "error: ");
    vfprintf(stderr, format, va);
    fprintf(stderr, ": %s\n", strerror(errno));
    va_end(va);
    exit(code);
}

/* errx - err() without the strerror */
static void errx(const int code, const char *format, ...) __printflike(2, 3);
static void errx(const int code, const char *format, ...) {
    va_list va;

    va_start(va, format);
    fprintf(stderr, "error: ");
    vfprintf(stderr, format, va);
    fprintf(stderr, "\n");
    va_end(va);
    exit(code);
}

/* warn - err() without the exit */
static void warn(const char *format, ...) __printflike(1, 2);
static void warn(const char *format, ...) {
    va_list va;

    va_start(va, format);
    fprintf(stderr, "warning: ");
    vfprintf(stderr, format, va);
    fprintf(stderr, ": %s\n", strerror(errno));
    va_end(va);
}
#endif

/* [->] LIST_* macros taken from FreeBSD's src/sys/sys/queue.h,v 1.56
 * Copyright (c) 1991, 1993
 *      The Regents of the University of California.  All rights reserved.
 *
 * Under a BSD license.
 */
#define LIST_HEAD(name, type)                                           \
struct name {                                                           \
        struct type *lh_first;  /* first element */                     \
}

#define LIST_HEAD_INITIALIZER(head)                                     \
        { NULL }

#define LIST_ENTRY(type)                                                \
struct {                                                                \
        struct type *le_next;   /* next element */                      \
        struct type **le_prev;  /* address of previous next element */  \
}

#define LIST_FIRST(head)        ((head)->lh_first)

#define LIST_FOREACH_SAFE(var, head, field, tvar)                       \
    for ((var) = LIST_FIRST((head));                                    \
        (var) && ((tvar) = LIST_NEXT((var), field), 1);                 \
        (var) = (tvar))

#define LIST_INSERT_HEAD(head, elm, field) do {                         \
        if ((LIST_NEXT((elm), field) = LIST_FIRST((head))) != NULL)     \
                LIST_FIRST((head))->field.le_prev = &LIST_NEXT((elm), field);\
        LIST_FIRST((head)) = (elm);                                     \
        (elm)->field.le_prev = &LIST_FIRST((head));                     \
} while (0)

#define LIST_NEXT(elm, field)   ((elm)->field.le_next)

#define LIST_REMOVE(elm, field) do {                                    \
        if (LIST_NEXT((elm), field) != NULL)                            \
                LIST_NEXT((elm), field)->field.le_prev =                \
                    (elm)->field.le_prev;                               \
        *(elm)->field.le_prev = LIST_NEXT((elm), field);                \
} while (0)
/* [<-] */

static LIST_HEAD(conn_list_head, connection) connlist =
    LIST_HEAD_INITIALIZER(conn_list_head);

struct connection {
    LIST_ENTRY(connection) entries;

    int socket;
    in_addr_t client;

    time_t last_active;
    enum {
        RECV_REQUEST,   /* receiving request */
        SEND_HEADER,    /* sending generated header */
        SEND_REPLY,     /* sending reply */
        DONE            /* connection closed, need to remove from queue */
    } state;

    /* char request[request_length+1] is null-terminated */
    char *request;
    size_t request_length;

    /* request fields */
    char *method, *url;
    char *header;
    size_t header_length, header_sent;
    int header_dont_free, header_only, http_code, conn_close;

    enum { REPLY_GENERATED, REPLY_FROMFILE } reply_type;
    char *reply;
    int reply_dont_free;
    int reply_fd;
#ifdef __linux__
    enum { USE_SENDFILE, USE_SPLICE, USE_BUFFER } file_transfer;
    int splice_pipe[2];
    size_t pipe_pending;   /* bytes in the pipe awaiting socket space */
#endif
    off_t reply_start, reply_length, reply_sent,
          total_sent; /* header + body = total, for logging */
};

/* If a connection is idle for timeout_secs or more, it gets closed and
 * removed from the connlist.
 */
static int timeout_secs = 30;
static char *keep_alive_field = NULL;

/* Time is cached in the event loop to avoid making an excessive number of
 * gettimeofday() calls.
 */
static time_t now;

/* To prevent a malformed request from eating up too much memory, die once the
 * request exceeds this many bytes:
 */
#define MAX_REQUEST_LENGTH 4000

static uint16_t bindport = 8123;
static int adb_loopback = 0;
static int sockin = -1;
static char **game_dirs;
static size_t game_dir_count;
static FILE *logfile;
static int accepting = 1;
static volatile sig_atomic_t running = 1;

static void poll_recv_request(struct connection *conn);
static void poll_send_header(struct connection *conn);
static void poll_send_reply(struct connection *conn);

/* close() that dies on error.  */
static void xclose(const int fd) {
    if (close(fd) == -1)
        err(1, "close()");
}

/* malloc that dies if it can't allocate. */
static void *xmalloc(const size_t size) {
    void *ptr = malloc(size);
    if (ptr == NULL)
        errx(1, "can't allocate %zu bytes", size);
    return ptr;
}

/* realloc() that dies if it can't reallocate. */
static void *xrealloc(void *original, const size_t size) {
    void *ptr = realloc(original, size);
    if (ptr == NULL)
        errx(1, "can't reallocate %zu bytes", size);
    return ptr;
}

/* strdup() that dies if it can't allocate.
 * Implement this ourselves since regular strdup() isn't C89.
 */
static char *xstrdup(const char *src) {
    size_t len = strlen(src) + 1;
    char *dest = xmalloc(len);
    memcpy(dest, src, len);
    return dest;
}

/* vasprintf() that dies if it fails. */
static unsigned int xvasprintf(char **ret, const char *format, va_list ap)
    __printflike(2,0);
static unsigned int xvasprintf(char **ret, const char *format, va_list ap) {
    int len = vasprintf(ret, format, ap);
    if (len == -1)
        errx(1, "out of memory in vasprintf()");
    return (unsigned int)len;
}

/* asprintf() that dies if it fails. */
static unsigned int xasprintf(char **ret, const char *format, ...)
    __printflike(2,3);
static unsigned int xasprintf(char **ret, const char *format, ...) {
    va_list va;
    unsigned int len;

    va_start(va, format);
    len = xvasprintf(ret, format, va);
    va_end(va);
    return len;
}

/* Append buffer code.  A somewhat efficient string buffer with pool-based
 * reallocation.
 */
#ifndef APBUF_INIT
# define APBUF_INIT 4096
#endif
#define APBUF_GROW APBUF_INIT
struct apbuf {
    size_t length, pool;
    char *str;
};

static struct apbuf *make_apbuf(void) {
    struct apbuf *buf = xmalloc(sizeof(struct apbuf));
    buf->length = 0;
    buf->pool = APBUF_INIT;
    buf->str = xmalloc(buf->pool);
    return buf;
}

/* Append s (of length len) to buf. */
static void appendl(struct apbuf *buf, const char *s, const size_t len) {
    size_t need = buf->length + len;
    if (buf->pool < need) {
        /* pool has dried up */
        while (buf->pool < need)
            buf->pool += APBUF_GROW;
        buf->str = xrealloc(buf->str, buf->pool);
    }
    memcpy(buf->str + buf->length, s, len);
    buf->length += len;
}

#ifdef __GNUC__
#define append(buf, s) appendl(buf, s, \
    (__builtin_constant_p(s) ? sizeof(s)-1 : strlen(s)) )
#else
static void append(struct apbuf *buf, const char *s) {
    appendl(buf, s, strlen(s));
}
#endif

/* Make the specified socket non-blocking. */
static void nonblock_socket(const int sock) {
    int flags = fcntl(sock, F_GETFL);

    if (flags == -1)
        err(1, "fcntl(F_GETFL)");
    flags |= O_NONBLOCK;
    if (fcntl(sock, F_SETFL, flags) == -1)
        err(1, "fcntl() to set O_NONBLOCK");
}

/* Split string out of src with range [left:right-1] */
static char *split_string(const char *src,
        const size_t left, const size_t right) {
    char *dest;
    assert(left <= right);

    dest = xmalloc(right - left + 1);
    memcpy(dest, src+left, right-left);
    dest[right-left] = '\0';
    return dest;
}

/* Bind like ThreadingHTTPServer: all IPv4 interfaces, or loopback for adb. */
static void init_sockin(void) {
    struct sockaddr_in addr = {0};
    int enabled = 1;
    sockin = socket(AF_INET, SOCK_STREAM, 0);
    if (sockin == -1 || sockin >= FD_SETSIZE)
        errx(1, "cannot allocate listening socket");
    if (setsockopt(sockin, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled)) == -1 ||
        setsockopt(sockin, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled)) == -1)
        err(1, "setsockopt");
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(adb_loopback ? INADDR_LOOPBACK : INADDR_ANY);
    addr.sin_port = htons(bindport);
    if (bind(sockin, (struct sockaddr *)&addr, sizeof(addr)) == -1)
        err(1, "bind(port %u)", bindport);
    if (listen(sockin, SOMAXCONN) == -1)
        err(1, "listen");
}

static void usage(const char *program) {
    printf("usage: %s [-h] [--port PORT] [--adb SERIAL] [--quiet] dirs [dirs ...]\n"
           "Serve game files over HTTP for PPSSPP.\n\n"
           "  dirs          directories holding the games, searched in order\n"
           "  --port PORT   listen on this port (default: 8123)\n"
           "  --adb SERIAL  run adb reverse for this device (repeatable)\n"
           "  --quiet       suppress request logs\n"
           "  -h, --help    show this help and exit\n", program);
}

static char *expand_user(const char *path) {
    if (path[0] != '~')
        return xstrdup(path);
    const char *suffix = strchr(path, '/');
    if (!suffix)
        suffix = path + strlen(path);
    const char *home_dir;
    if (suffix == path + 1) {
        home_dir = getenv("HOME");
        if (!home_dir) {
            struct passwd *pw = getpwuid(getuid());
            home_dir = pw ? pw->pw_dir : NULL;
        }
    } else {
        char *user = split_string(path, 1, (size_t)(suffix - path));
        struct passwd *pw = getpwnam(user);
        home_dir = pw ? pw->pw_dir : NULL;
        free(user);
    }
    if (!home_dir)
        return xstrdup(path);
    char *expanded;
    xasprintf(&expanded, "%s%s", home_dir, suffix);
    return expanded;
}

static void adb_reverse(const char *serial) {
    char endpoint[16];
    snprintf(endpoint, sizeof(endpoint), "tcp:%u", bindport);
    pid_t pid = fork();
    if (pid < 0)
        err(1, "fork adb");
    if (pid == 0) {
        execlp("adb", "adb", "-s", serial, "reverse", endpoint, endpoint, (char *)NULL);
        perror("exec adb");
        _exit(127);
    }
    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR)
            err(1, "waitpid adb");
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        errx(1, "adb reverse failed for %s", serial);
}

/* Python int() accepts a sign, surrounding whitespace and digit separators.
 * Saturate huge values: an oversized range start is out of bounds, while an
 * oversized end or suffix is clamped to the file size. */
static int parse_decimal(const char *s, long long *result) {
    while (isspace((unsigned char)*s)) s++;
    int negative = *s == '-';
    if (negative || *s == '+') s++;
    if (!isdigit((unsigned char)*s)) return 0;
    long long value = 0;
    do {
        int digit = *s++ - '0';
        if (value > (LLONG_MAX - digit) / 10)
            value = LLONG_MAX;
        else
            value = value * 10 + digit;
        if (*s == '_' && isdigit((unsigned char)s[1])) s++;
    } while (isdigit((unsigned char)*s));
    while (isspace((unsigned char)*s)) s++;
    *result = negative ? -value : value;
    return *s == '\0';
}

static int option_matches(const char *name, const char *arg, size_t len) {
    return len > 2 && strncmp(name, arg, len) == 0;
}

static int looks_like_option(const char *arg) {
    if (arg[0] != '-' || !arg[1])
        return 0;
    /* argparse treats negative numbers as values/positional arguments. */
    const char *s = arg + 1;
    while (isdigit((unsigned char)*s)) s++;
    if (*s == '.' && isdigit((unsigned char)s[1])) {
        s++;
        while (isdigit((unsigned char)*s)) s++;
    }
    if (!*s) return 0;
    const char *space = strchr(arg, ' ');
    if (!space) return 1;
    const char *equals = strchr(arg, '=');
    if (!equals || equals > space) return 0;
    size_t len = (size_t)(equals - arg);
    return option_matches("--adb", arg, len) || option_matches("--port", arg, len) ||
           option_matches("--help", arg, len) || option_matches("--quiet", arg, len);
}

static void parse_commandline(int argc, char **argv) {
    game_dirs = xmalloc((size_t)argc * sizeof(*game_dirs));
    const char **devices = xmalloc((size_t)argc * sizeof(*devices));
    size_t device_count = 0;
    int options = 1, dirs_finished = 0;
    long long port = bindport;
    logfile = stderr;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (options && strcmp(arg, "--") == 0) {
            options = 0;
            continue;
        }
        if (!options || !looks_like_option(arg)) {
            if (dirs_finished)
                errx(2, "unexpected directory after options: %s", arg);
            game_dirs[game_dir_count++] = expand_user(arg);
            continue;
        }
        dirs_finished = game_dir_count != 0;
        const char *value = strchr(arg, '=');
        size_t len = value ? (size_t)(value - arg) : strlen(arg);
        if (strcmp(arg, "-h") == 0 || option_matches("--help", arg, len)) {
            if (value) errx(2, "--help takes no argument");
            free(devices);
            usage(argv[0]);
            exit(0);
        }
        if (option_matches("--quiet", arg, len)) {
            if (value) errx(2, "--quiet takes no argument");
            logfile = NULL;
            continue;
        }
        int port_option = option_matches("--port", arg, len);
        if (!port_option && !option_matches("--adb", arg, len))
            errx(2, "unrecognized argument: %s", arg);
        if (value) {
            value++;
        } else {
            if (++i == argc || looks_like_option(argv[i]))
                errx(2, "expected an argument for %s", arg);
            value = argv[i];
        }
        if (port_option) {
            if (!parse_decimal(value, &port)) errx(2, "invalid port: %s", value);
        } else {
            devices[device_count++] = value;
        }
    }
    if (!game_dir_count) errx(2, "at least one game directory is required");
    for (size_t i = 0; i < game_dir_count; i++) {
        struct stat st;
        if (stat(game_dirs[i], &st) < 0 || !S_ISDIR(st.st_mode))
            errx(1, "Not a directory: %s", game_dirs[i]);
    }
    if (port < 0 || port > 65535)
        errx(1, "port out of range: %lld", port);
    bindport = (uint16_t)port;
    adb_loopback = device_count != 0;
    for (size_t i = 0; i < device_count; i++)
        adb_reverse(devices[i]);
    free(devices);
}

/* Allocate and initialize an empty connection. */
static struct connection *new_connection(void) {
    struct connection *conn = xmalloc(sizeof(struct connection));

    conn->socket = -1;
    memset(&conn->client, 0, sizeof(conn->client));
    conn->last_active = now;
    conn->request = NULL;
    conn->request_length = 0;
    conn->method = NULL;
    conn->url = NULL;
    conn->header = NULL;
    conn->header_length = 0;
    conn->header_sent = 0;
    conn->header_dont_free = 0;
    conn->header_only = 0;
    conn->http_code = 0;
    conn->conn_close = 1;
    conn->reply = NULL;
    conn->reply_dont_free = 0;
    conn->reply_fd = -1;
#ifdef __linux__
    conn->file_transfer = USE_SENDFILE;
    conn->pipe_pending = 0;
#endif
    conn->reply_start = 0;
    conn->reply_length = 0;
    conn->reply_sent = 0;
    conn->total_sent = 0;

    /* Make it harmless so it gets garbage-collected if it should, for some
     * reason, fail to be correctly filled out.
     */
    conn->state = DONE;

    return conn;
}

/* Accept a connection from sockin and add it to the connection queue. */
static void accept_connection(void) {
    struct sockaddr_in addrin = {0};
    socklen_t sin_size = sizeof(addrin);
    struct connection *conn;
    int fd = accept(sockin, (struct sockaddr *)&addrin, &sin_size);

    if (fd == -1) {
        /* Failed to accept, but try to keep serving existing connections. */
        if (errno == EMFILE || errno == ENFILE) accepting = 0;
        warn("accept()");
        return;
    }

    if (fd >= FD_SETSIZE) {
        xclose(fd);
        return;
    }

    /* Allocate and initialize struct connection. */
    conn = new_connection();
    conn->socket = fd;
    nonblock_socket(conn->socket);
    conn->state = RECV_REQUEST;

    conn->client = addrin.sin_addr.s_addr;
    LIST_INSERT_HEAD(&connlist, conn, entries);

    if (debug)
        printf("accepted connection from %s:%u (fd %d)\n",
               inet_ntoa(addrin.sin_addr), ntohs(addrin.sin_port), conn->socket);

    /* Try to read straight away rather than going through another iteration
     * of the select() loop.
     */
    poll_recv_request(conn);
}

/* Should this character be logencoded?
 */
static int needs_logencoding(const unsigned char c) {
    return ((c <= 0x1F) || (c >= 0x7F) || (c == '"'));
}

/* Encode string for logging.
 */
static void logencode(const char *src, char *dest) {
    static const char hex[] = "0123456789ABCDEF";
    int i, j;

    for (i = j = 0; src[i] != '\0'; i++) {
        if (needs_logencoding((unsigned char)src[i])) {
            dest[j++] = '%';
            dest[j++] = hex[(src[i] >> 4) & 0xF];
            dest[j++] = hex[ src[i]       & 0xF];
        }
        else
            dest[j++] = src[i];
    }
    dest[j] = '\0';
}

/* Format [when] as a CLF date format, stored in the specified buffer.  The same
 * buffer is returned for convenience.
 */
#define CLF_DATE_LEN 29 /* strlen("[10/Oct/2000:13:55:36 -0700]")+1 */
static char *clf_date(char *dest, const time_t when) {
    time_t when_copy = when;
    if (strftime(dest, CLF_DATE_LEN,
                 "[%d/%b/%Y:%H:%M:%S %z]", localtime(&when_copy)) == 0) {
        dest[0] = 0;
    }
    return dest;
}

/* Add a connection's details to the logfile. */
static void log_connection(const struct connection *conn) {
    if (!logfile || !conn->method || !conn->url || !conn->http_code)
        return;
    char *url = xmalloc(strlen(conn->url) * 3 + 1);
    char *method = xmalloc(strlen(conn->method) * 3 + 1);
    logencode(conn->url, url);
    logencode(conn->method, method);
    char date[CLF_DATE_LEN];
    struct in_addr addr = { .s_addr = conn->client };
    fprintf(logfile, "%s - - %s \"%s %s HTTP/1.1\" %d %llu\n",
            inet_ntoa(addr), clf_date(date, now), method, url,
            conn->http_code, llu(conn->total_sent));
    free(url);
    free(method);
}

/* Log a connection, then cleanly deallocate its internals. */
static void free_connection(struct connection *conn) {
    if (debug) printf("free_connection(%d)\n", conn->socket);
    log_connection(conn);
    if (conn->socket != -1) xclose(conn->socket);
    if (conn->request != NULL) free(conn->request);
    if (conn->method != NULL) free(conn->method);
    if (conn->url != NULL) free(conn->url);
    if (conn->header != NULL && !conn->header_dont_free) free(conn->header);
    if (conn->reply != NULL && !conn->reply_dont_free) free(conn->reply);
    if (conn->reply_fd != -1) xclose(conn->reply_fd);
#ifdef __linux__
    if (conn->file_transfer == USE_SPLICE) {
        xclose(conn->splice_pipe[0]);
        xclose(conn->splice_pipe[1]);
    }
#endif
    /* If we ran out of sockets, try to resume accepting. */
    accepting = 1;
}

/* Recycle a finished connection for HTTP/1.1 Keep-Alive. */
static void recycle_connection(struct connection *conn) {
    int socket_tmp = conn->socket;
    if (debug)
        printf("recycle_connection(%d)\n", socket_tmp);
    conn->socket = -1; /* so free_connection() doesn't close it */
    free_connection(conn);
    conn->socket = socket_tmp;

    /* don't reset conn->client */
    conn->request = NULL;
    conn->request_length = 0;
    conn->method = NULL;
    conn->url = NULL;
    conn->header = NULL;
    conn->header_length = 0;
    conn->header_sent = 0;
    conn->header_dont_free = 0;
    conn->header_only = 0;
    conn->http_code = 0;
    conn->conn_close = 1;
    conn->reply = NULL;
    conn->reply_dont_free = 0;
    conn->reply_fd = -1;
#ifdef __linux__
    conn->file_transfer = USE_SENDFILE;
    conn->pipe_pending = 0;
#endif
    conn->reply_start = 0;
    conn->reply_length = 0;
    conn->reply_sent = 0;
    conn->total_sent = 0;

    conn->state = RECV_REQUEST; /* ready for another */
}

/* Expire idle connections in the event loop. */
static void poll_check_timeout(struct connection *conn) {
    if (timeout_secs > 0) {
        if (now - conn->last_active >= timeout_secs) {
            if (debug)
                printf("poll_check_timeout(%d) closing connection\n",
                       conn->socket);
            conn->conn_close = 1;
            conn->state = DONE;
        }
    }
}

/* Format [when] as an RFC1123 date, stored in the specified buffer.  The same
 * buffer is returned for convenience.
 */
#define DATE_LEN 30 /* strlen("Fri, 28 Feb 2003 00:02:08 GMT")+1 */
static char *rfc1123_date(char *dest, const time_t when) {
    time_t when_copy = when;
    if (strftime(dest, DATE_LEN,
                 "%a, %d %b %Y %H:%M:%S GMT", gmtime(&when_copy)) == 0) {
        dest[0] = 0;
    }
    return dest;
}

/* Decode URL by converting %XX (where XX are hexadecimal digits) to the
 * character it represents.  Don't forget to free the return value.
 */
static char *urldecode(const char *url) {
    size_t i, pos, len = strlen(url);
    char *out = xmalloc(len+1);

    for (i = 0, pos = 0; i < len; i++) {
        if ((url[i] == '%') && (i+2 < len) &&
            isxdigit(url[i+1]) && isxdigit(url[i+2])) {
            /* decode %XX */
#define HEX_TO_DIGIT(hex) ( \
    ((hex) >= 'A' && (hex) <= 'F') ? ((hex)-'A'+10): \
    ((hex) >= 'a' && (hex) <= 'f') ? ((hex)-'a'+10): \
    ((hex)-'0') )

            out[pos++] = HEX_TO_DIGIT(url[i+1]) * 16 +
                         HEX_TO_DIGIT(url[i+2]);
            if (out[pos - 1] == '\0') {
                free(out);
                return NULL;
            }
            i += 2;
#undef HEX_TO_DIGIT
        } else {
            /* straight copy */
            out[pos++] = url[i];
        }
    }
    out[pos] = '\0';
    return out;
}

/* In-place convert an absolute-form URL like "http://host:port/foo.html"
 * into just "/foo.html"
 *
 * This accommodates proxies like goproxy and is also required by
 * https://www.rfc-editor.org/info/rfc9112/#section-3.2.2
 */
static void normalize_path(char *url) {
    size_t pos = 0;
    if (strncmp(url, "http://", 7) == 0) {
        pos += 7;
    } else if (strncmp(url, "https://", 8) == 0) {
        pos += 8;
    }
    if (pos > 0) {
        while (url[pos] && url[pos] != '/') {
            pos++;
        }
        memmove(url, url+pos, strlen(url)+1-pos);
    }
}

/* Returns Connection or Keep-Alive header, depending on conn_close. */
static const char *keep_alive(const struct connection *conn)
{
    return (conn->conn_close ? "Connection: close\r\n" : keep_alive_field);
}

/* "Generated by " + pkgname + " on " + date + "\n"
 *  1234567890123               1234            2 ('\n' and '\0')
 */
static char _generated_on_buf[13 + sizeof("serve_games") - 1 + 4 + DATE_LEN + 2];
static const char *generated_on(const char date[DATE_LEN]) {
    snprintf(_generated_on_buf, sizeof(_generated_on_buf),
            "Generated by %s on %s\n",
            "serve_games", date);
    return _generated_on_buf;
}

/* A default reply for any (erroneous) occasion. */
static void default_reply(struct connection *conn,
        const int errcode, const char *errname, const char *format, ...)
        __printflike(4, 5);
static void default_reply(struct connection *conn,
        const int errcode, const char *errname, const char *format, ...) {
    char *reason, date[DATE_LEN];
    va_list va;

    va_start(va, format);
    xvasprintf(&reason, format, va);
    va_end(va);

    conn->conn_close = 1;
    rfc1123_date(date, now);

    conn->reply_length = xasprintf(&(conn->reply),
     "<!DOCTYPE html><html><head><title>%d %s</title></head><body>\n"
     "<h1>%s</h1>\n" /* errname */
     "%s\n" /* reason */
     "<hr>\n"
     "%s" /* generated on */
     "</body></html>\n",
     errcode, errname, errname, reason, generated_on(date));
    free(reason);

    conn->header_length = xasprintf(&(conn->header),
     "HTTP/1.1 %d %s\r\n"
     "Date: %s\r\n"
     "Accept-Ranges: bytes\r\n"
     "%s" /* keep-alive */
     "Content-Length: %llu\r\n"
     "Content-Type: text/html; charset=UTF-8\r\n"
     "\r\n",
     errcode, errname, date, keep_alive(conn), llu(conn->reply_length));

    conn->reply_type = REPLY_GENERATED;
    conn->http_code = errcode;

    /* Reset reply_start in case the request set a range. */
    conn->reply_start = 0;
}

static char *parse_field(const struct connection *conn, const char *field) {
    size_t bound1, bound2;
    char *pos;

    /* The field being matched must start with a newline. */
    assert(field[0] == '\n');

    /* find start */
    pos = strcasestr(conn->request, field);
    if (pos == NULL)
        return NULL;
    assert(pos >= conn->request);
    bound1 = (size_t)(pos - conn->request) + strlen(field);

    /* find end */
    for (bound2 = bound1;
         ((bound2 < conn->request_length) &&
          (conn->request[bound2] != '\r') &&
          (conn->request[bound2] != '\n'));
         bound2++)
            ;

    /* copy to buffer */
    return split_string(conn->request, bound1, bound2);
}

static int parse_request(struct connection *conn) {
    size_t bound1, bound2;
    char *tmp;

    /* parse method */
    for (bound1 = 0;
        (bound1 < conn->request_length) &&
        (conn->request[bound1] != ' ');
        bound1++)
            ;

    conn->method = split_string(conn->request, 0, bound1);

    /* parse url */
    for (;
        (bound1 < conn->request_length) &&
        (conn->request[bound1] == ' ');
        bound1++)
            ;

    if (bound1 == conn->request_length)
        return 0; /* fail */

    for (bound2 = bound1 + 1;
        (bound2 < conn->request_length) &&
        (conn->request[bound2] != ' ') &&
        (conn->request[bound2] != '\r') &&
        (conn->request[bound2] != '\n');
        bound2++) {
        if (conn->request[bound2] == '\0') {
            /* don't allow ascii nul in URL */
            return 0;
        }
    }
    conn->url = split_string(conn->request, bound1, bound2);

    /* parse protocol to determine conn_close */
    if (conn->request[bound2] == ' ') {
        char *proto;
        for (bound1 = bound2;
            (bound1 < conn->request_length) &&
            (conn->request[bound1] == ' ');
            bound1++)
                ;

        for (bound2 = bound1 + 1;
            (bound2 < conn->request_length) &&
            (conn->request[bound2] != ' ') &&
            (conn->request[bound2] != '\r') &&
            (conn->request[bound2] != '\n');
            bound2++)
                ;

        if (conn->request[bound2] != '\r' && conn->request[bound2] != '\n')
            return 0; /* extra tokens after HTTP version */
        proto = split_string(conn->request, bound1, bound2);
        if (strcasecmp(proto, "HTTP/1.1") == 0)
            conn->conn_close = 0;
        else if (strcasecmp(proto, "HTTP/1.0") != 0) {
            free(proto);
            return 0; /* unknown version or literal space in request-target */
        }
        free(proto);
    }

    /* parse connection field */
    tmp = parse_field(conn, "\nConnection:");
    if (tmp != NULL) {
        const char *value = tmp + strspn(tmp, " \t");
        if (strcasecmp(value, "close") == 0)
            conn->conn_close = 1;
        else if (strcasecmp(value, "keep-alive") == 0)
            conn->conn_close = 0;
        free(tmp);
    }

    return 1;
}

static int needs_encoding(char c) {
    /* Is this an unreserved character according to
     * https://tools.ietf.org/html/rfc3986#section-2.3
     */
    if (c >= 'a' && c <= 'z') return 0;
    if (c >= 'A' && c <= 'Z') return 0;
    if (c >= '0' && c <= '9') return 0;
    switch (c) {
        case '-':
        case '.':
        case '_':
        case '~':
        /* Allow reserved char '/' so we can urlencode() request URLs. */
        case '/':
            return 0;
    }
    return 1;
}

/* Encode string to be an RFC3986-compliant URL part.
 * Contributed by nf.
 */
static void urlencode(const char *src, char *dest) {
    static const char hex[] = "0123456789ABCDEF";
    int i, j;

    for (i = j = 0; src[i] != '\0'; i++) {
        if (needs_encoding(src[i])) {
            dest[j++] = '%';
            dest[j++] = hex[(src[i] >> 4) & 0xF];
            dest[j++] = hex[ src[i]       & 0xF];
        } else {
            dest[j++] = src[i];
        }
    }
    dest[j] = '\0';
}

static void game_response(struct connection *conn, int code, const char *reason,
                          const char *type_headers, const char *content_range) {
    char date[DATE_LEN];
    conn->http_code = code;
    conn->header_length = xasprintf(&conn->header,
        "HTTP/1.1 %d %s\r\nDate: %s\r\n%s%s%sContent-Length: %llu\r\n\r\n",
        code, reason, rfc1123_date(date, now), keep_alive(conn), type_headers,
        content_range, llu(conn->reply_length));
}

static int compare_names(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void generate_dir_listing(struct connection *conn) {
    size_t count = 0, capacity = 0;
    char **names = NULL;
    int failed = 0;
    for (size_t i = 0; i < game_dir_count; i++) {
        DIR *dir = opendir(game_dirs[i]);
        if (!dir) {
            failed = 1;
            break;
        }
        struct dirent *entry;
        while (1) {
            errno = 0;
            entry = readdir(dir);
            if (!entry) {
                failed = errno != 0;
                break;
            }
            struct stat st;
            if (fstatat(dirfd(dir), entry->d_name, &st, 0) || !S_ISREG(st.st_mode))
                continue;
            if (count == capacity) {
                capacity = capacity ? capacity * 2 : 32;
                names = xrealloc(names, capacity * sizeof(*names));
            }
            names[count++] = xstrdup(entry->d_name);
        }
        closedir(dir);
        if (failed) break;
    }
    if (failed) {
        default_reply(conn, 500, "Internal Server Error", "Unable to list game directory.");
    } else {
        if (count > 1) qsort(names, count, sizeof(*names), compare_names);
        struct apbuf *listing = make_apbuf();
        for (size_t i = 0; i < count; i++) {
            if (i && strcmp(names[i], names[i - 1]) == 0)
                continue;
            char *encoded = xmalloc(strlen(names[i]) * 3 + 1);
            urlencode(names[i], encoded);
            appendl(listing, encoded, strlen(encoded));
            append(listing, "\n");
            free(encoded);
        }
        conn->reply = listing->str;
        conn->reply_length = (off_t)listing->length;
        free(listing);
        conn->reply_type = REPLY_GENERATED;
        game_response(conn, 200, "OK", "Content-Type: text/plain; charset=utf-8\r\n", "");
    }
    for (size_t i = 0; i < count; i++) free(names[i]);
    free(names);
}

/* Parse the first range against the actual file size. Endpoints are inclusive. */
static int byte_range(char *field, off_t size, off_t *from, off_t *to) {
    field[strcspn(field, ",")] = '\0';
    char *last = strchr(field, '-');
    if (last) *last++ = '\0';
    long long n;
    if (*field) {
        if (!parse_decimal(field, &n) || n < 0 || n >= size) return 0;
        *from = (off_t)n;
        if (last && *last) {
            if (!parse_decimal(last, &n) || n < *from) return 0;
            if (n < *to) *to = (off_t)n;
        }
    } else {
        if (!last || !parse_decimal(last, &n) || n <= 0) return 0;
        *from = n >= size ? 0 : size - (off_t)n;
    }
    return *from <= *to;
}

static void serve_file(struct connection *conn, off_t size) {
    char *field = parse_field(conn, "\nRange:");
    int partial = 0;
    char content_range[128] = "";
    off_t from = 0, to = size - 1;
    if (field) {
        char *value = field + strspn(field, " \t");
        if (strncmp(value, "bytes=", 6) == 0) {
            if (byte_range(value + 6, size, &from, &to)) {
                partial = 1;
                snprintf(content_range, sizeof(content_range),
                    "Content-Range: bytes %llu-%llu/%llu\r\n", llu(from), llu(to), llu(size));
            } else {
                snprintf(content_range, sizeof(content_range),
                         "Content-Range: bytes */%llu\r\n", llu(size));
                conn->header_only = 1;
                game_response(conn, 416, "Range Not Satisfiable", "", content_range);
                free(field);
                return;
            }
        }
        free(field);
    }
    conn->reply_type = REPLY_FROMFILE;
    conn->reply_start = from;
    conn->reply_length = to - from + 1;
    game_response(conn, partial ? 206 : 200, partial ? "Partial Content" : "OK",
                  "Accept-Ranges: bytes\r\nContent-Type: application/octet-stream\r\n",
                  content_range);
}

/* Open the first regular file under this name. Keep the same descriptor for
 * the size check and for sending, even if the directory changes meanwhile. */
static int open_game(const char *name, struct stat *st) {
    for (size_t i = 0; i < game_dir_count; i++) {
        char *target;
        xasprintf(&target, "%s/%s", game_dirs[i], name);
        int fd = open(target, O_RDONLY | O_NONBLOCK | O_NOCTTY);
        if (fd < 0 && errno == EACCES && stat(target, st) == 0 && S_ISREG(st->st_mode)) {
            free(target);
            errno = EACCES;
            return -1;
        }
        free(target);
        if (fd < 0) continue;
        if (fstat(fd, st) == 0 && S_ISREG(st->st_mode))
            return fd;
        xclose(fd);
    }
    errno = ENOENT;
    return -1;
}

static void process_get(struct connection *conn) {
    char *path = xstrdup(conn->url);
    normalize_path(path);
    path[strcspn(path, "?#")] = '\0';
    if (strcmp(path, "/") == 0) {
        free(path);
        generate_dir_listing(conn);
        return;
    }
    char *decoded = urldecode(path);
    free(path);
    const char *name = decoded ? decoded + strspn(decoded, "/") : "";
    if (!*name || strpbrk(name, "/\\") || !strcmp(name, ".") || !strcmp(name, "..")) {
        free(decoded);
        default_reply(conn, 404, "Not Found", "Game file not found.");
        return;
    }
    struct stat st;
    conn->reply_fd = open_game(name, &st);
    int error = errno;
    free(decoded);
    if (conn->reply_fd >= 0)
        serve_file(conn, st.st_size);
    else if (error == EACCES)
        default_reply(conn, 403, "Forbidden", "Unreadable game file.");
    else
        default_reply(conn, 404, "Not Found", "Game file not found.");
}

/* Process a request: build the header and reply, advance state. */
static void process_request(struct connection *conn) {

    if (!parse_request(conn)) {
        conn->conn_close = 1;
        default_reply(conn, 400, "Bad Request",
            "You sent a request that the server couldn't understand.");
    }
    else if (strcmp(conn->method, "GET") == 0) {
        process_get(conn);
    }
    else if (strcmp(conn->method, "HEAD") == 0) {
        process_get(conn);
        conn->header_only = 1;
    }
    else {
        default_reply(conn, 501, "Not Implemented",
                      "The method you specified is not implemented.");
    }

    /* advance state */
    conn->state = SEND_HEADER;

    /* request not needed anymore */
    free(conn->request);
    conn->request = NULL; /* important: don't free it again later */
}

/* Receiving request. */
static void poll_recv_request(struct connection *conn) {
    char buf[1<<15];
    ssize_t recvd;

    assert(conn->state == RECV_REQUEST);
    recvd = recv(conn->socket, buf, sizeof(buf), 0);
    if (debug)
        printf("poll_recv_request(%d) got %d bytes\n",
               conn->socket, (int)recvd);
    if (recvd < 1) {
        if (recvd == -1) {
            if (errno == EAGAIN) {
                if (debug) printf("poll_recv_request would have blocked\n");
                return;
            }
            if (debug) printf("recv(%d) error: %s\n",
                conn->socket, strerror(errno));
        }
        conn->conn_close = 1;
        conn->state = DONE;
        return;
    }
    conn->last_active = now;

    /* append to conn->request */
    assert(recvd > 0);
    conn->request = xrealloc(
        conn->request, conn->request_length + (size_t)recvd + 1);
    memcpy(conn->request+conn->request_length, buf, (size_t)recvd);
    conn->request_length += (size_t)recvd;
    conn->request[conn->request_length] = 0;

    if (conn->request_length > MAX_REQUEST_LENGTH) {
        conn->conn_close = 1;
        default_reply(conn, 413, "Request Entity Too Large",
                      "Your request was dropped because it was too long.");
        conn->state = SEND_HEADER;
    } else if ((conn->request_length >= 4 &&
               memcmp(conn->request + conn->request_length - 4, "\r\n\r\n", 4) == 0) ||
               (conn->request_length >= 2 &&
               memcmp(conn->request + conn->request_length - 2, "\n\n", 2) == 0)) {
        process_request(conn);
    }

    /* if we've moved on to the next state, try to send right away, instead of
     * going through another iteration of the select() loop.
     */
    if (conn->state == SEND_HEADER)
        poll_send_header(conn);
}

/* Sending header.  Assumes conn->header is not NULL. */
static void poll_send_header(struct connection *conn) {
    ssize_t sent;

    assert(conn->state == SEND_HEADER);
    assert(conn->header_length == strlen(conn->header));

    sent = send(conn->socket,
                conn->header + conn->header_sent,
                conn->header_length - conn->header_sent,
                0);
    conn->last_active = now;
    if (debug)
        printf("poll_send_header(%d) sent %d bytes\n",
               conn->socket, (int)sent);

    /* handle any errors (-1) or closure (0) in send() */
    if (sent < 1) {
        if ((sent == -1) && (errno == EAGAIN)) {
            if (debug) printf("poll_send_header would have blocked\n");
            return;
        }
        if (debug && (sent == -1))
            printf("send(%d) error: %s\n", conn->socket, strerror(errno));
        conn->conn_close = 1;
        conn->state = DONE;
        return;
    }
    assert(sent > 0);
    conn->header_sent += (size_t)sent;
    conn->total_sent += (size_t)sent;

    /* check if we're done sending header */
    if (conn->header_sent == conn->header_length) {
        if (conn->header_only || conn->reply_length == 0)
            conn->state = DONE;
        else {
            conn->state = SEND_REPLY;
            /* go straight on to body, don't go through another iteration of
             * the select() loop.
             */
            poll_send_reply(conn);
        }
    }
}

#ifdef __linux__
static int transfer_unsupported(int error) {
    return error == EINVAL || error == ENOSYS || error == EOPNOTSUPP || error == EXDEV;
}

/* Drain staged bytes before filling the pipe again. A short socket write or
 * EAGAIN leaves the remaining bytes in this connection's pipe. */
static ssize_t send_via_pipe(struct connection *conn, off_t offset, size_t size) {
    if (conn->pipe_pending == 0) {
        loff_t pos = offset;
        ssize_t n = splice(conn->reply_fd, &pos, conn->splice_pipe[1], NULL,
                           size, SPLICE_F_NONBLOCK);
        if (n <= 0)
            return n;
        conn->pipe_pending = (size_t)n;
    }
    ssize_t sent = splice(conn->splice_pipe[0], NULL, conn->socket, NULL,
                          conn->pipe_pending, SPLICE_F_NONBLOCK);
    if (sent > 0)
        conn->pipe_pending -= (size_t)sent;
    return sent;
}
#endif

/* Return only bytes delivered to the socket. All fallback paths resume at
 * that offset, including when the pipe contains data from a previous fill. */
static ssize_t send_from_file(struct connection *conn, size_t size) {
    off_t offset = conn->reply_start + conn->reply_sent;
    if (size > (1U << 20))
        size = 1U << 20;
#ifdef __linux__
    if (conn->file_transfer == USE_SENDFILE) {
        ssize_t sent = sendfile(conn->socket, conn->reply_fd, &offset, size);
        if (sent >= 0 || !transfer_unsupported(errno))
            return sent;
        if (pipe2(conn->splice_pipe, O_NONBLOCK | O_CLOEXEC) == 0)
            conn->file_transfer = USE_SPLICE;
        else
            conn->file_transfer = USE_BUFFER;
    }
    if (conn->file_transfer == USE_SPLICE) {
        ssize_t sent = send_via_pipe(conn, offset, size);
        if (sent >= 0 || !transfer_unsupported(errno))
            return sent;
        xclose(conn->splice_pipe[0]);
        xclose(conn->splice_pipe[1]);
        conn->file_transfer = USE_BUFFER;
    }
#elif defined(__FreeBSD__)
    off_t sent = 0;
    int ret = sendfile(conn->reply_fd, conn->socket, offset, size, NULL, &sent, 0);
    return (ret == -1 && sent == 0) ? -1 : sent;
#elif defined(__sun__)
    return sendfile(conn->socket, conn->reply_fd, &offset, size);
#endif
    char buffer[1U << 15];
    size_t amount = size < sizeof(buffer) ? size : sizeof(buffer);
    ssize_t n = pread(conn->reply_fd, buffer, amount, offset);
    return n > 0 ? send(conn->socket, buffer, (size_t)n, 0) : n;
}

/* Sending reply. */
static void poll_send_reply(struct connection *conn)
{
    ssize_t sent;
    /* off_t can be wider than size_t, avoid overflow in send_len */
    const size_t max_size_t = ~((size_t)0);
    off_t send_len = conn->reply_length - conn->reply_sent;
    if (llu(send_len) > max_size_t) send_len = (off_t)max_size_t;

    assert(conn->state == SEND_REPLY);
    assert(!conn->header_only);
    if (conn->reply_type == REPLY_GENERATED) {
        assert(conn->reply_length >= conn->reply_sent);
        sent = send(conn->socket,
            conn->reply + conn->reply_start + conn->reply_sent,
            (size_t)send_len, 0);
    }
    else {
        errno = 0;
        assert(conn->reply_length >= conn->reply_sent);
        sent = send_from_file(conn, (size_t)send_len);
        if (debug && (sent < 1))
            printf("send_from_file returned %lld (errno=%d %s)\n",
                (long long)sent, errno, strerror(errno));
    }
    conn->last_active = now;
    if (debug)
        printf("poll_send_reply(%d) sent %d: %llu+[%llu-%llu] of %llu\n",
               conn->socket, (int)sent, llu(conn->reply_start),
               llu(conn->reply_sent), llu(conn->reply_sent + sent - 1),
               llu(conn->reply_length));

    /* handle any errors (-1) or closure (0) in send() */
    if (sent < 1) {
        if (sent == -1) {
            if (errno == EAGAIN || errno == EINTR) {
                if (debug)
                    printf("poll_send_reply would have blocked\n");
                return;
            }
            if (debug)
                printf("send(%d) error: %s\n", conn->socket, strerror(errno));
        }
        else if (sent == 0) {
            if (debug)
                printf("send(%d) closure\n", conn->socket);
        }
        conn->conn_close = 1;
        conn->state = DONE;
        return;
    }
    conn->reply_sent += sent;
    conn->total_sent += (size_t)sent;

    /* check if we're done sending */
    if (conn->reply_sent == conn->reply_length)
        conn->state = DONE;
}

/* Main loop of the httpd - a select() and then delegation to accept
 * connections, handle receiving of requests, and sending of replies.
 */
static void httpd_poll(void) {
    fd_set recv_set, send_set;
    int max_fd, select_ret;
    struct connection *conn, *next;
    int bother_with_timeout = 0;
    struct timeval timeout, t0, t1;

    timeout.tv_sec = timeout_secs;
    timeout.tv_usec = 0;

    FD_ZERO(&recv_set);
    FD_ZERO(&send_set);
    max_fd = 0;

    /* set recv/send fd_sets */
#define MAX_FD_SET(sock, fdset) do { FD_SET(sock,fdset); \
                                max_fd = (max_fd<sock) ? sock : max_fd; } \
                                while (0)
    if (accepting) MAX_FD_SET(sockin, &recv_set);

    LIST_FOREACH_SAFE(conn, &connlist, entries, next) {
        switch (conn->state) {
        case DONE:
            /* do nothing, no connection should be left in this state */
            break;

        case RECV_REQUEST:
            MAX_FD_SET(conn->socket, &recv_set);
            bother_with_timeout = 1;
            break;

        case SEND_HEADER:
        case SEND_REPLY:
            MAX_FD_SET(conn->socket, &send_set);
            bother_with_timeout = 1;
            break;
        }
    }
#undef MAX_FD_SET

#if defined(__has_feature)
# if __has_feature(memory_sanitizer)
    __msan_unpoison(&recv_set, sizeof(recv_set));
    __msan_unpoison(&send_set, sizeof(send_set));
# endif
#endif

    /* -select- */
    if (timeout_secs == 0) {
        bother_with_timeout = 0;
    }
    if (debug) {
        printf("select() with max_fd %d timeout %d\n",
                max_fd, bother_with_timeout ? (int)timeout.tv_sec : 0);
        gettimeofday(&t0, NULL);
    }
    select_ret = select(max_fd + 1, &recv_set, &send_set, NULL,
        (bother_with_timeout) ? &timeout : NULL);
    if (select_ret == 0) {
        if (!bother_with_timeout)
            errx(1, "select() timed out");
    }
    if (select_ret == -1) {
        if (errno == EINTR)
            return; /* interrupted by signal */
        else
            err(1, "select() failed");
    }
    if (debug) {
        long long sec, usec;
        gettimeofday(&t1, NULL);
        sec = t1.tv_sec - t0.tv_sec;
        usec = t1.tv_usec - t0.tv_usec;
        if (usec < 0) {
            usec += 1000000;
            sec--;
        }
        printf("select() returned %d after %lld.%06lld secs\n",
                select_ret, sec, usec);
    }

    /* update time */
    now = time(NULL);

    /* poll connections that select() says need attention */
    if (FD_ISSET(sockin, &recv_set))
        accept_connection();

    LIST_FOREACH_SAFE(conn, &connlist, entries, next) {
        poll_check_timeout(conn);
        switch (conn->state) {
        case RECV_REQUEST:
            if (FD_ISSET(conn->socket, &recv_set)) poll_recv_request(conn);
            break;

        case SEND_HEADER:
            if (FD_ISSET(conn->socket, &send_set)) poll_send_header(conn);
            break;

        case SEND_REPLY:
            if (FD_ISSET(conn->socket, &send_set)) poll_send_reply(conn);
            break;

        case DONE:
            /* (handled later; ignore for now as it's a valid state) */
            break;
        }

        /* Handling SEND_REPLY could have set the state to done. */
        if (conn->state == DONE) {
            /* clean out finished connection */
            if (conn->conn_close) {
                LIST_REMOVE(conn, entries);
                free_connection(conn);
                free(conn);
            } else {
                recycle_connection(conn);
            }
        }
    }
}

static void stop_running(int sig unused) {
    running = 0;
}

/* Execution starts here. */
int main(int argc, char **argv) {
    parse_commandline(argc, argv);
    xasprintf(&keep_alive_field, "Keep-Alive: timeout=%d\r\n", timeout_secs);
    init_sockin();

    /* signals */
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR)
        err(1, "signal(ignore SIGPIPE)");
    if (signal(SIGINT, stop_running) == SIG_ERR)
        err(1, "signal(SIGINT)");
    if (signal(SIGTERM, stop_running) == SIG_ERR)
        err(1, "signal(SIGTERM)");

    printf("Serving on port %u\n", bindport);
    fflush(stdout);
    while (running) httpd_poll();

    /* clean exit */
    xclose(sockin);
    /* close and free connections */
    {
        struct connection *conn, *next;

        LIST_FOREACH_SAFE(conn, &connlist, entries, next) {
            LIST_REMOVE(conn, entries);
            free_connection(conn);
            free(conn);
        }
    }

    for (size_t i = 0; i < game_dir_count; i++) free(game_dirs[i]);
    free(game_dirs);
    free(keep_alive_field);

    return 0;
}

/* vim:set ts=4 sw=4 sts=4 expandtab tw=78: */
