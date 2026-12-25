/*
 * QuickJS C library
 *
 * Copyright (c) 2017-2021 Fabrice Bellard
 * Copyright (c) 2017-2021 Charlie Gordon
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

/* enable the socket API of the 'os' module (os.socket .. os.socketpair).
   It relies on Winsock or POSIX sockets. Build with -DUSE_NETWORK=0 to leave
   the socket API out; the event loop is unaffected. */
#ifndef USE_NETWORK
#define USE_NETWORK 1
#endif

#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <inttypes.h>
#include <string.h>
#include <assert.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/time.h>
#include <time.h>
#include <signal.h>
#include <limits.h>
#include <sys/stat.h>
#include <dirent.h>
#if defined(_WIN32)
/* winsock2.h must precede windows.h; WSAPoll needs Vista+.
   The Windows event loop waits on sockets only (WSAPoll) and its wakers are
   sockets too, so Winsock is required even with USE_NETWORK=0: this header
   is not guarded by it. */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <winsock2.h>
#if USE_NETWORK
#include <ws2tcpip.h>
#endif
#include <windows.h>
#include <conio.h>
#include <utime.h>
#else
#include <dlfcn.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <sys/types.h>
#include <poll.h>
#if USE_NETWORK
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#endif

#if defined(__FreeBSD__)
extern char **environ;
#endif

#if defined(__APPLE__) || defined(__FreeBSD__)
typedef sig_t sighandler_t;
#endif

#if defined(__APPLE__)
#if !defined(environ)
#include <crt_externs.h>
#define environ (*_NSGetEnviron())
#endif
#endif /* __APPLE__ */

#endif

/* enable the os.Worker API. It relies on POSIX threads */
#define USE_WORKER

/* the async DNS resolver is a thread too */
#if defined(USE_WORKER) || USE_NETWORK
#include <pthread.h>
#include <stdatomic.h>
#endif

#include "cutils.h"
#include "list.h"
#include "quickjs-libc.h"

#if !defined(PATH_MAX)
#define PATH_MAX 4096
#endif

#if !defined(ECANCELED)
#define ECANCELED 125
#endif

/* unified pollfd type: POSIX poll() / Win WSAPoll() share the dispatch logic */
#if defined(_WIN32)
typedef WSAPOLLFD js_pollfd;
#define JS_SOCK(fd) ((SOCKET)(fd))
/* Winsock recv/send take an int length */
#define JS_SOCK_LEN(n) ((int)((n) > INT_MAX ? INT_MAX : (n)))
#define JS_WAKER_READ_FD(w) ((intptr_t)(w).read_sock)
#define JS_EAGAIN WSAEWOULDBLOCK
#define JS_EALREADY WSAEALREADY
#define JS_EISCONN WSAEISCONN
#define JS_EOPNOTSUPP WSAEOPNOTSUPP
#define JS_SOCK_INPROGRESS(err) ((err) == -WSAEWOULDBLOCK || (err) == -WSAEINPROGRESS)
#define JS_SOCK_WOULDBLOCK(err) ((err) == -WSAEWOULDBLOCK)
#else
typedef struct pollfd js_pollfd;
#define JS_SOCK(fd) ((int)(fd))
#define JS_SOCK_LEN(n) ((size_t)(n))
#define JS_WAKER_READ_FD(w) ((intptr_t)(w).read_fd)
#define JS_EAGAIN EAGAIN
#define JS_EALREADY EALREADY
#define JS_EISCONN EISCONN
#define JS_EOPNOTSUPP EOPNOTSUPP
#define JS_SOCK_INPROGRESS(err) ((err) == -EINPROGRESS || (err) == -EAGAIN || \
                                 (err) == -EWOULDBLOCK)
#define JS_SOCK_WOULDBLOCK(err) ((err) == -EAGAIN || (err) == -EWOULDBLOCK)
#endif

#if USE_NETWORK
typedef enum {
    MAGIC_SOCKET_RECV,
    MAGIC_SOCKET_SEND,
    MAGIC_SOCKET_RECVFROM,
    MAGIC_SOCKET_SENDTO,
    MAGIC_SOCKET_CONNECT,
    MAGIC_SOCKET_ACCEPT,
} MagicSocket;
#endif

typedef struct {
    struct list_head link;
    int fd;
    int poll_fd_index; /* temporary use in js_os_poll() */
    JSValue rw_func[2];
} JSOSRWHandler;

#if USE_NETWORK
/* one pending async socket operation; polled via poll_fd_index */
typedef struct {
    struct list_head link;
    intptr_t sockfd;
    MagicSocket magic;
    int poll_fd_index; /* temporary use in js_os_poll() */
    int flags; /* MSG_* for recv/send/recvfrom/sendto */
    int revents; /* last poll result of the socket, set before dispatch; used by OOB recvs */
    int64_t oob_retry; /* OOB recv: until this time in ms data readiness is not polled */
    uint64_t length;
    size_t offset;
    JSValue bufval;
    struct sockaddr_storage sockaddr; /* for sendto() */
    JSValue resolve;
    JSValue reject;
} JSOSSockHandler;

/* registry entry: every live socket created by this runtime */
typedef struct {
    struct list_head link;
    intptr_t handle;
} JSOSockHandle;
#endif

typedef struct {
    struct list_head link;
    int sig_num;
    JSValue func;
} JSOSSignalHandler;

typedef struct {
    struct list_head link;
    int timer_id;
    int64_t timeout;
    JSValue func;
} JSOSTimer;

typedef struct {
    struct list_head link;
    uint8_t *data;
    size_t data_len;
    /* list of SharedArrayBuffers, necessary to free the message */
    uint8_t **sab_tab;
    size_t sab_tab_len;
} JSWorkerMessage;

typedef struct JSWaker {
#ifdef _WIN32
    /* loopback socketpair: WSAPoll only waits on sockets, so the waker
       cannot be a kernel event handle */
    SOCKET read_sock;
    SOCKET write_sock;
#else
    int read_fd;
    int write_fd;
#endif
} JSWaker;

typedef struct {
    int ref_count;
#ifdef USE_WORKER
    pthread_mutex_t mutex;
#endif
    struct list_head msg_queue; /* list of JSWorkerMessage.link */
    JSWaker waker;
} JSWorkerMessagePipe;

typedef struct {
    struct list_head link;
    JSWorkerMessagePipe *recv_pipe;
    JSValue on_message_func;
    int poll_fd_index; /* temporary use in js_os_poll() */
} JSWorkerMessageHandler;

typedef struct {
    struct list_head link;
    JSValue promise;
    JSValue reason;
} JSRejectedPromiseEntry;

#if USE_NETWORK
/* one async DNS request. The resolver thread only touches the C fields
   (node/service/hints/sockaddr/ai/host/serv/err); resolve/reject are touched
   only on the main thread when draining the done queue. */
typedef struct JSResolverRequest {
    struct list_head link;
    int type; /* 0 = getaddrinfo, 1 = getnameinfo */
    char *node;
    char *service;
    struct addrinfo hints;
    struct sockaddr_storage sockaddr;
    int ni_flags;
    struct addrinfo *ai; /* getaddrinfo result chain */
    char *host; /* getnameinfo result */
    char *serv; /* getnameinfo result */
    int err;
    JSValue resolve;
    JSValue reject;
} JSResolverRequest;

/* single persistent resolver thread doing blocking DNS off the main loop */
typedef struct {
    pthread_t thread;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    struct list_head pending; /* list of JSResolverRequest.link */
    struct list_head done; /* list of JSResolverRequest.link */
    JSWaker waker;
    atomic_int stop;
    BOOL started;
    int outstanding; /* submitted-but-not-drained requests; main thread only */
} JSResolver;
#endif

#if defined(_WIN32)
struct JSStdinState; /* lazy helper thread backing os.read(0) */
#endif

typedef struct JSThreadState {
    struct list_head os_rw_handlers; /* list of JSOSRWHandler.link */
#if USE_NETWORK
    struct list_head os_sock_handlers; /* list of JSOSSockHandler.link */
    struct list_head os_sock_handles; /* registry of JSOSockHandle.link */
#endif
    struct list_head os_signal_handlers; /* list JSOSSignalHandler.link */
    struct list_head os_timers; /* list of JSOSTimer.link */
    struct list_head port_list; /* list of JSWorkerMessageHandler.link */
    struct list_head rejected_promise_list; /* list of JSRejectedPromiseEntry.link */
    int eval_script_recurse; /* only used in the main thread */
    int next_timer_id; /* for setTimeout() */
    /* not used in the main thread */
    JSWorkerMessagePipe *recv_pipe, *send_pipe;
    /* used by Atomics.notify to wake up other JSRuntimes for
       Atomics.waitAsync() */
    JSWaker atomics_async_waker;
#if USE_NETWORK
    JSResolver resolver;
#endif
    js_pollfd *poll_fds;
    int poll_fds_size;
#if defined(_WIN32)
    struct JSStdinState *stdin_state;
#endif
} JSThreadState;

static uint64_t os_pending_signals;
static int (*os_poll_func)(JSContext *ctx);

#if USE_NETWORK
/* drain completed async DNS requests on the main thread (defined later) */
static void js_resolver_drain(JSContext *ctx);
/* socket registry/close helpers used by os.close() (defined later) */
static void js_sock_close(intptr_t handle);
static JSOSockHandle *js_os_sock_lookup(JSThreadState *ts, intptr_t handle);
static void js_os_sock_unregister(JSRuntime *rt, intptr_t handle);
static void js_os_sock_cancel(JSContext *ctx, intptr_t sockfd);
#endif
#if defined(_WIN32)
/* stdin is not a socket: a helper thread backs os.read(0) (defined later) */
static int js_stdin_start(JSThreadState *ts);
static ssize_t js_stdin_read(JSThreadState *ts, uint8_t *buf, size_t len);
static void js_stdin_stop(JSThreadState *ts);
#endif

static void js_std_dbuf_init(JSContext *ctx, DynBuf *s)
{
    dbuf_init2(s, JS_GetRuntime(ctx), (DynBufReallocFunc *)js_realloc_rt);
}

static BOOL my_isdigit(int c)
{
    return (c >= '0' && c <= '9');
}

#if USE_NETWORK
/* Convert a JS {family?, addr, port} object to a sockaddr_storage. When
   .family is omitted it is taken from getsockname(sockfd); without a socket
   (sockfd < 0) it is taken from the address text (':' means AF_INET6). Returns
   0 on success, -1 on error (a JS exception is pending). */
static int JS_ToSockaddrStruct(JSContext *ctx, JSValue addr,
    struct sockaddr_storage *sockaddr, intptr_t sockfd)
{
    JSValue val;
    const char *addr_str;
    uint32_t port, family;
    int ret;

    /* zero the whole storage so padding/flowinfo/scope_id are not garbage */
    memset(sockaddr, 0, sizeof(*sockaddr));
    val = JS_GetPropertyStr(ctx, addr, "addr");
    if (JS_IsException(val))
        return -1;
    addr_str = JS_ToCString(ctx, val);
    JS_FreeValue(ctx, val);
    if (!addr_str)
        return -1;
    val = JS_GetPropertyStr(ctx, addr, "family");
    if (JS_IsException(val)) {
        JS_FreeCString(ctx, addr_str);
        return -1;
    }
    if (JS_IsUndefined(val)) {
        struct sockaddr_storage saddr;
        socklen_t len = sizeof(saddr);
        memset(&saddr, 0, sizeof(saddr));
        if (sockfd >= 0 && getsockname(JS_SOCK(sockfd), (struct sockaddr *)&saddr, &len) == 0) {
            family = saddr.ss_family;
        } else {
            /* no socket to ask (getnameinfo): take the family from the
               address text */
            family = strchr(addr_str, ':') ? AF_INET6 : AF_INET;
        }
        JS_FreeValue(ctx, val);
    } else {
        ret = JS_ToUint32(ctx, &family, val);
        JS_FreeValue(ctx, val);
        if (ret) {
            JS_FreeCString(ctx, addr_str);
            return -1;
        }
    }
    if (family != AF_INET && family != AF_INET6) {
        JS_FreeCString(ctx, addr_str);
        JS_ThrowTypeError(ctx, "invalid sockaddr family");
        return -1;
    }
    sockaddr->ss_family = family;

    void *sin_addr = family == AF_INET ?
        (void *)&((struct sockaddr_in *)sockaddr)->sin_addr :
        (void *)&((struct sockaddr_in6 *)sockaddr)->sin6_addr;
    ret = inet_pton(sockaddr->ss_family, addr_str, sin_addr);
    JS_FreeCString(ctx, addr_str);
    if (ret != 1) {
        JS_ThrowTypeError(ctx, "invalid sockaddr addr");
        return -1;
    }

    val = JS_GetPropertyStr(ctx, addr, "port");
    ret = JS_ToUint32(ctx, &port, val);
    JS_FreeValue(ctx, val);
    if (ret)
        return -1;
    if (port > 65535) {
        JS_ThrowRangeError(ctx, "invalid sockaddr port");
        return -1;
    }
    if (family == AF_INET)
        ((struct sockaddr_in *)sockaddr)->sin_port = htons(port);
    else
        ((struct sockaddr_in6 *)sockaddr)->sin6_port = htons(port);

    return 0;
}

/* Build a JS {family, port, addr} object from a sockaddr_storage. */
static JSValue JS_ToSockaddrObj(JSContext *ctx, struct sockaddr_storage *sockaddr)
{
    JSValue obj, prop;
    char ip_str[INET6_ADDRSTRLEN];
    const char *ip_ptr;
    struct sockaddr_in *sockaddr4 = (struct sockaddr_in *)sockaddr;
    struct sockaddr_in6 *sockaddr6 = (struct sockaddr_in6 *)sockaddr;

    obj = JS_NewObject(ctx);
    if (JS_IsException(obj))
        return JS_EXCEPTION;

    prop = JS_NewUint32(ctx, sockaddr->ss_family);
    JS_DefinePropertyValueStr(ctx, obj, "family", prop, JS_PROP_C_W_E);

    uint16_t sin_port = sockaddr->ss_family == AF_INET ? sockaddr4->sin_port :
                        sockaddr->ss_family == AF_INET6 ? sockaddr6->sin6_port : 0;
    prop = JS_NewUint32(ctx, ntohs(sin_port));
    JS_DefinePropertyValueStr(ctx, obj, "port", prop, JS_PROP_C_W_E);

    void *sin_addr = sockaddr->ss_family == AF_INET ? (void *)&sockaddr4->sin_addr :
                     sockaddr->ss_family == AF_INET6 ? (void *)&sockaddr6->sin6_addr : NULL;
    socklen_t sin_len = sockaddr->ss_family == AF_INET ? INET_ADDRSTRLEN :
                        sockaddr->ss_family == AF_INET6 ? INET6_ADDRSTRLEN : 0;
    ip_ptr = inet_ntop(sockaddr->ss_family, sin_addr, ip_str, sin_len);
    prop = ip_ptr ? JS_NewString(ctx, ip_ptr) : JS_NULL;
    JS_DefinePropertyValueStr(ctx, obj, "addr", prop, JS_PROP_C_W_E);
    return obj;
}

/* sockaddr length for the family stored in a sockaddr_storage */
static socklen_t js_sockaddr_len(const struct sockaddr_storage *ss)
{
    if (ss->ss_family == AF_INET)
        return sizeof(struct sockaddr_in);
    if (ss->ss_family == AF_INET6)
        return sizeof(struct sockaddr_in6);
    return 0;
}
#endif /* USE_NETWORK */

/* XXX: use 'o' and 'O' for object using JS_PrintValue() ? */
static JSValue js_printf_internal(JSContext *ctx,
                                  int argc, JSValueConst *argv, FILE *fp)
{
    char fmtbuf[32];
    uint8_t cbuf[UTF8_CHAR_LEN_MAX+1];
    JSValue res;
    DynBuf dbuf;
    const char *fmt_str = NULL;
    const uint8_t *fmt, *fmt_end;
    const uint8_t *p;
    char *q;
    int i, c, len, mod;
    size_t fmt_len;
    int32_t int32_arg;
    int64_t int64_arg;
    double double_arg;
    const char *string_arg;
    /* Use indirect call to dbuf_printf to prevent gcc warning */
    int (*dbuf_printf_fun)(DynBuf *s, const char *fmt, ...) = (void*)dbuf_printf;

    js_std_dbuf_init(ctx, &dbuf);

    if (argc > 0) {
        fmt_str = JS_ToCStringLen(ctx, &fmt_len, argv[0]);
        if (!fmt_str)
            goto fail;

        i = 1;
        fmt = (const uint8_t *)fmt_str;
        fmt_end = fmt + fmt_len;
        while (fmt < fmt_end) {
            for (p = fmt; fmt < fmt_end && *fmt != '%'; fmt++)
                continue;
            dbuf_put(&dbuf, p, fmt - p);
            if (fmt >= fmt_end)
                break;
            q = fmtbuf;
            *q++ = *fmt++;  /* copy '%' */

            /* flags */
            for(;;) {
                c = *fmt;
                if (c == '0' || c == '#' || c == '+' || c == '-' || c == ' ' ||
                    c == '\'') {
                    if (q >= fmtbuf + sizeof(fmtbuf) - 1)
                        goto invalid;
                    *q++ = c;
                    fmt++;
                } else {
                    break;
                }
            }
            /* width */
            if (*fmt == '*') {
                if (i >= argc)
                    goto missing;
                if (JS_ToInt32(ctx, &int32_arg, argv[i++]))
                    goto fail;
                q += snprintf(q, fmtbuf + sizeof(fmtbuf) - q, "%d", int32_arg);
                fmt++;
            } else {
                while (my_isdigit(*fmt)) {
                    if (q >= fmtbuf + sizeof(fmtbuf) - 1)
                        goto invalid;
                    *q++ = *fmt++;
                }
            }
            if (*fmt == '.') {
                if (q >= fmtbuf + sizeof(fmtbuf) - 1)
                    goto invalid;
                *q++ = *fmt++;
                if (*fmt == '*') {
                    if (i >= argc)
                        goto missing;
                    if (JS_ToInt32(ctx, &int32_arg, argv[i++]))
                        goto fail;
                    q += snprintf(q, fmtbuf + sizeof(fmtbuf) - q, "%d", int32_arg);
                    fmt++;
                } else {
                    while (my_isdigit(*fmt)) {
                        if (q >= fmtbuf + sizeof(fmtbuf) - 1)
                            goto invalid;
                        *q++ = *fmt++;
                    }
                }
            }

            /* we only support the "l" modifier for 64 bit numbers */
            mod = ' ';
            if (*fmt == 'l') {
                mod = *fmt++;
            }

            /* type */
            c = *fmt++;
            if (q >= fmtbuf + sizeof(fmtbuf) - 1)
                goto invalid;
            *q++ = c;
            *q = '\0';

            switch (c) {
            case 'c':
                if (i >= argc)
                    goto missing;
                if (JS_IsString(argv[i])) {
                    string_arg = JS_ToCString(ctx, argv[i++]);
                    if (!string_arg)
                        goto fail;
                    int32_arg = unicode_from_utf8((const uint8_t *)string_arg, UTF8_CHAR_LEN_MAX, &p);
                    JS_FreeCString(ctx, string_arg);
                } else {
                    if (JS_ToInt32(ctx, &int32_arg, argv[i++]))
                        goto fail;
                }
                /* handle utf-8 encoding explicitly */
                if ((unsigned)int32_arg > 0x10FFFF)
                    int32_arg = 0xFFFD;
                /* ignore conversion flags, width and precision */
                len = unicode_to_utf8(cbuf, int32_arg);
                dbuf_put(&dbuf, cbuf, len);
                break;

            case 'd':
            case 'i':
            case 'o':
            case 'u':
            case 'x':
            case 'X':
                if (i >= argc)
                    goto missing;
                if (JS_ToInt64Ext(ctx, &int64_arg, argv[i++]))
                    goto fail;
                if (mod == 'l') {
                    /* 64 bit number */
#if defined(_WIN32)
                    if (q >= fmtbuf + sizeof(fmtbuf) - 3)
                        goto invalid;
                    q[2] = q[-1];
                    q[-1] = 'I';
                    q[0] = '6';
                    q[1] = '4';
                    q[3] = '\0';
                    dbuf_printf_fun(&dbuf, fmtbuf, (int64_t)int64_arg);
#else
                    if (q >= fmtbuf + sizeof(fmtbuf) - 2)
                        goto invalid;
                    q[1] = q[-1];
                    q[-1] = q[0] = 'l';
                    q[2] = '\0';
                    dbuf_printf_fun(&dbuf, fmtbuf, (long long)int64_arg);
#endif
                } else {
                    dbuf_printf_fun(&dbuf, fmtbuf, (int)int64_arg);
                }
                break;

            case 's':
                if (i >= argc)
                    goto missing;
                /* XXX: handle strings containing null characters */
                string_arg = JS_ToCString(ctx, argv[i++]);
                if (!string_arg)
                    goto fail;
                dbuf_printf_fun(&dbuf, fmtbuf, string_arg);
                JS_FreeCString(ctx, string_arg);
                break;

            case 'e':
            case 'f':
            case 'g':
            case 'a':
            case 'E':
            case 'F':
            case 'G':
            case 'A':
                if (i >= argc)
                    goto missing;
                if (JS_ToFloat64(ctx, &double_arg, argv[i++]))
                    goto fail;
                dbuf_printf_fun(&dbuf, fmtbuf, double_arg);
                break;

            case '%':
                dbuf_putc(&dbuf, '%');
                break;

            default:
                /* XXX: should support an extension mechanism */
            invalid:
                JS_ThrowTypeError(ctx, "invalid conversion specifier in format string");
                goto fail;
            missing:
                JS_ThrowReferenceError(ctx, "missing argument for conversion specifier");
                goto fail;
            }
        }
        JS_FreeCString(ctx, fmt_str);
    }
    if (dbuf.error) {
        res = JS_ThrowOutOfMemory(ctx);
    } else {
        if (fp) {
            len = fwrite(dbuf.buf, 1, dbuf.size, fp);
            res = JS_NewInt32(ctx, len);
        } else {
            res = JS_NewStringLen(ctx, (char *)dbuf.buf, dbuf.size);
        }
    }
    dbuf_free(&dbuf);
    return res;

fail:
    JS_FreeCString(ctx, fmt_str);
    dbuf_free(&dbuf);
    return JS_EXCEPTION;
}

uint8_t *js_load_file(JSContext *ctx, size_t *pbuf_len, const char *filename)
{
    FILE *f;
    uint8_t *buf;
    size_t buf_len;
    long lret;

    f = fopen(filename, "rb");
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) < 0)
        goto fail;
    lret = ftell(f);
    if (lret < 0)
        goto fail;
    /* XXX: on Linux, ftell() return LONG_MAX for directories */
    if (lret == LONG_MAX) {
        errno = EISDIR;
        goto fail;
    }
    buf_len = lret;
    if (fseek(f, 0, SEEK_SET) < 0)
        goto fail;
    if (ctx)
        buf = js_malloc(ctx, buf_len + 1);
    else
        buf = malloc(buf_len + 1);
    if (!buf)
        goto fail;
    if (fread(buf, 1, buf_len, f) != buf_len) {
        errno = EIO;
        if (ctx)
            js_free(ctx, buf);
        else
            free(buf);
    fail:
        fclose(f);
        return NULL;
    }
    buf[buf_len] = '\0';
    fclose(f);
    *pbuf_len = buf_len;
    return buf;
}

/* load and evaluate a file */
static JSValue js_loadScript(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    uint8_t *buf;
    const char *filename;
    JSValue ret;
    size_t buf_len;

    filename = JS_ToCString(ctx, argv[0]);
    if (!filename)
        return JS_EXCEPTION;
    buf = js_load_file(ctx, &buf_len, filename);
    if (!buf) {
        JS_ThrowReferenceError(ctx, "could not load '%s'", filename);
        JS_FreeCString(ctx, filename);
        return JS_EXCEPTION;
    }
    ret = JS_Eval(ctx, (char *)buf, buf_len, filename,
                  JS_EVAL_TYPE_GLOBAL);
    js_free(ctx, buf);
    JS_FreeCString(ctx, filename);
    return ret;
}

/* load a file as a UTF-8 encoded string */
static JSValue js_std_loadFile(JSContext *ctx, JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    uint8_t *buf;
    const char *filename;
    JSValue ret;
    size_t buf_len;

    filename = JS_ToCString(ctx, argv[0]);
    if (!filename)
        return JS_EXCEPTION;
    buf = js_load_file(ctx, &buf_len, filename);
    JS_FreeCString(ctx, filename);
    if (!buf)
        return JS_NULL;
    ret = JS_NewStringLen(ctx, (char *)buf, buf_len);
    js_free(ctx, buf);
    return ret;
}

typedef JSModuleDef *(JSInitModuleFunc)(JSContext *ctx,
                                        const char *module_name);


#if defined(_WIN32)
static JSModuleDef *js_module_loader_so(JSContext *ctx,
                                        const char *module_name)
{
    JS_ThrowReferenceError(ctx, "shared library modules are not supported yet");
    return NULL;
}
#else
static JSModuleDef *js_module_loader_so(JSContext *ctx,
                                        const char *module_name)
{
    JSModuleDef *m;
    void *hd;
    JSInitModuleFunc *init;
    char *filename;

    if (!strchr(module_name, '/')) {
        /* must add a '/' so that the DLL is not searched in the
           system library paths */
        filename = js_malloc(ctx, strlen(module_name) + 2 + 1);
        if (!filename)
            return NULL;
        strcpy(filename, "./");
        strcpy(filename + 2, module_name);
    } else {
        filename = (char *)module_name;
    }

    /* C module */
    hd = dlopen(filename, RTLD_NOW | RTLD_LOCAL);
    if (filename != module_name)
        js_free(ctx, filename);
    if (!hd) {
        JS_ThrowReferenceError(ctx, "could not load module filename '%s' as shared library",
                               module_name);
        goto fail;
    }

    init = dlsym(hd, "js_init_module");
    if (!init) {
        JS_ThrowReferenceError(ctx, "could not load module filename '%s': js_init_module not found",
                               module_name);
        goto fail;
    }

    m = init(ctx, module_name);
    if (!m) {
        JS_ThrowReferenceError(ctx, "could not load module filename '%s': initialization error",
                               module_name);
    fail:
        if (hd)
            dlclose(hd);
        return NULL;
    }
    return m;
}
#endif /* !_WIN32 */

int js_module_set_import_meta(JSContext *ctx, JSValueConst func_val,
                              JS_BOOL use_realpath, JS_BOOL is_main)
{
    JSModuleDef *m;
    char buf[PATH_MAX + 16];
    JSValue meta_obj;
    JSAtom module_name_atom;
    const char *module_name;

    assert(JS_VALUE_GET_TAG(func_val) == JS_TAG_MODULE);
    m = JS_VALUE_GET_PTR(func_val);

    module_name_atom = JS_GetModuleName(ctx, m);
    module_name = JS_AtomToCString(ctx, module_name_atom);
    JS_FreeAtom(ctx, module_name_atom);
    if (!module_name)
        return -1;
    if (!strchr(module_name, ':')) {
        strcpy(buf, "file://");
#if !defined(_WIN32)
        /* realpath() cannot be used with modules compiled with qjsc
           because the corresponding module source code is not
           necessarily present */
        if (use_realpath) {
            char *res = realpath(module_name, buf + strlen(buf));
            if (!res) {
                JS_ThrowTypeError(ctx, "realpath failure");
                JS_FreeCString(ctx, module_name);
                return -1;
            }
        } else
#endif
        {
            pstrcat(buf, sizeof(buf), module_name);
        }
    } else {
        pstrcpy(buf, sizeof(buf), module_name);
    }
    JS_FreeCString(ctx, module_name);

    meta_obj = JS_GetImportMeta(ctx, m);
    if (JS_IsException(meta_obj))
        return -1;
    JS_DefinePropertyValueStr(ctx, meta_obj, "url",
                              JS_NewString(ctx, buf),
                              JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, meta_obj, "main",
                              JS_NewBool(ctx, is_main),
                              JS_PROP_C_W_E);
    JS_FreeValue(ctx, meta_obj);
    return 0;
}

static int json_module_init(JSContext *ctx, JSModuleDef *m)
{
    JSValue val;
    val = JS_GetModulePrivateValue(ctx, m);
    JS_SetModuleExport(ctx, m, "default", val);
    return 0;
}

static JSModuleDef *create_data_module(JSContext *ctx, const char *module_name, JSValue val)
{
    JSModuleDef *m;
    m = JS_NewCModule(ctx, module_name, json_module_init);
    if (!m) {
        JS_FreeValue(ctx, val);
        return NULL;
    }
    /* only export the "default" symbol which will contain the JSON object */
    JS_AddModuleExport(ctx, m, "default");
    JS_SetModulePrivateValue(ctx, m, val);
    return m;
}

/* in order to conform with the specification, only the keys should be
   tested and not the associated values. */
int js_module_check_attributes(JSContext *ctx, void *opaque,
                               JSValueConst attributes)
{
    JSPropertyEnum *tab;
    uint32_t i, len;
    int ret;
    const char *cstr;
    size_t cstr_len;
    
    if (JS_GetOwnPropertyNames(ctx, &tab, &len, attributes, JS_GPN_ENUM_ONLY | JS_GPN_STRING_MASK))
        return -1;
    ret = 0;
    for(i = 0; i < len; i++) {
        cstr = JS_AtomToCStringLen(ctx, &cstr_len, tab[i].atom);
        if (!cstr) {
            ret = -1;
            break;
        }
        if (!(cstr_len == 4 && !memcmp(cstr, "type", cstr_len))) {
            JS_ThrowTypeError(ctx, "import attribute '%s' is not supported", cstr);
            ret = -1;
        }
        JS_FreeCString(ctx, cstr);
        if (ret)
            break;
    }
    JS_FreePropertyEnum(ctx, tab, len);
    return ret;
}

/* return the module type according to 'attributes' or -1 if error */
int js_module_import_type(JSContext *ctx, JSValueConst attributes)
{
    JSValue str;
    const char *cstr;
    size_t len;
    BOOL res;

    if (JS_IsUndefined(attributes))
        return JS_IMPORT_TYPE_JS;
    str = JS_GetPropertyStr(ctx, attributes, "type");
    if (JS_IsException(str))
        return -1;
    if (!JS_IsString(str))
        return JS_IMPORT_TYPE_JS;
    cstr = JS_ToCStringLen(ctx, &len, str);
    JS_FreeValue(ctx, str);
    if (!cstr)
        return -1;
    /* XXX: raise an error if unknown type ? */
    if (len == 4 && !memcmp(cstr, "json", len)) {
        res = JS_IMPORT_TYPE_JSON;
    } else if (len == 5 && !memcmp(cstr, "json5", len)) {
        res = JS_IMPORT_TYPE_JSON5;
    } else if (len == 4 && !memcmp(cstr, "text", len)) {
        res = JS_IMPORT_TYPE_TEXT;
    } else if (len == 5 && !memcmp(cstr, "bytes", len)) {
        res = JS_IMPORT_TYPE_BYTES;
    } else {
        /* unknown type - throw error */
        JS_ThrowTypeError(ctx, "unsupported module type: '%s'", cstr);
        res = -1;
    }
    JS_FreeCString(ctx, cstr);
    return res;
}

JSModuleDef *js_module_loader(JSContext *ctx,
                              const char *module_name, void *opaque,
                              JSValueConst attributes)
{
    JSModuleDef *m;
    
    if (has_suffix(module_name, ".so")) {
        m = js_module_loader_so(ctx, module_name);
    } else {
        size_t buf_len;
        uint8_t *buf;
        int type;
        JSValue val;
        
        type = js_module_import_type(ctx, attributes);
        if (type < 0)
            return NULL;

        buf = js_load_file(ctx, &buf_len, module_name);
        if (!buf) {
            JS_ThrowReferenceError(ctx, "could not load module filename '%s'",
                                   module_name);
            return NULL;
        }

        /* the .json suffix only selects the JSON type when no type attribute
           was given, so that e.g. 'with { type: "text" }' is honored */
        if (type == JS_IMPORT_TYPE_JS) {
            if (has_suffix(module_name, ".json"))
                type = JS_IMPORT_TYPE_JSON;
        }

        switch(type) {
        case JS_IMPORT_TYPE_JS:
            val = JS_Eval(ctx, (char *)buf, buf_len, module_name,
                          JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
            break;
        case JS_IMPORT_TYPE_JSON:
        case JS_IMPORT_TYPE_JSON5:
            {
                int flags;
                if (type == JS_IMPORT_TYPE_JSON5)
                    flags = JS_PARSE_JSON_EXT;
                else
                    flags = 0;
                val = JS_ParseJSON2(ctx, (char *)buf, buf_len, module_name, flags);
            }
            break;
        case JS_IMPORT_TYPE_TEXT:
            val = JS_NewStringLen(ctx, (char *)buf, buf_len);
            break;
        case JS_IMPORT_TYPE_BYTES:
            val = JS_NewUint8ArrayCopy2(ctx, (uint8_t *)buf, buf_len, TRUE);
            break;
        default:
            val = JS_ThrowInternalError(ctx, "unhandled import type");
            break;
        }
        js_free(ctx, buf);
        if (JS_IsException(val))
            return NULL;
        
        if (type == JS_IMPORT_TYPE_JS) {
            js_module_set_import_meta(ctx, val, TRUE, FALSE);
            /* the module is already referenced, so we must free it */
            m = JS_VALUE_GET_PTR(val);
            JS_FreeValue(ctx, val);
        } else {
            m = create_data_module(ctx, module_name, val);
            if (!m)
                return NULL;
        }
    }
    return m;
}

static JSValue js_std_exit(JSContext *ctx, JSValueConst this_val,
                           int argc, JSValueConst *argv)
{
    int status;
    if (JS_ToInt32(ctx, &status, argv[0]))
        status = -1;
    exit(status);
    return JS_UNDEFINED;
}

static JSValue js_std_getenv(JSContext *ctx, JSValueConst this_val,
                           int argc, JSValueConst *argv)
{
    const char *name, *str;
    name = JS_ToCString(ctx, argv[0]);
    if (!name)
        return JS_EXCEPTION;
    str = getenv(name);
    JS_FreeCString(ctx, name);
    if (!str)
        return JS_UNDEFINED;
    else
        return JS_NewString(ctx, str);
}

#if defined(_WIN32)
static void setenv(const char *name, const char *value, int overwrite)
{
    char *str;
    size_t name_len, value_len;
    name_len = strlen(name);
    value_len = strlen(value);
    str = malloc(name_len + 1 + value_len + 1);
    memcpy(str, name, name_len);
    str[name_len] = '=';
    memcpy(str + name_len + 1, value, value_len);
    str[name_len + 1 + value_len] = '\0';
    _putenv(str);
    free(str);
}

static void unsetenv(const char *name)
{
    setenv(name, "", TRUE);
}
#endif /* _WIN32 */

static JSValue js_std_setenv(JSContext *ctx, JSValueConst this_val,
                           int argc, JSValueConst *argv)
{
    const char *name, *value;
    name = JS_ToCString(ctx, argv[0]);
    if (!name)
        return JS_EXCEPTION;
    value = JS_ToCString(ctx, argv[1]);
    if (!value) {
        JS_FreeCString(ctx, name);
        return JS_EXCEPTION;
    }
    setenv(name, value, TRUE);
    JS_FreeCString(ctx, name);
    JS_FreeCString(ctx, value);
    return JS_UNDEFINED;
}

static JSValue js_std_unsetenv(JSContext *ctx, JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    const char *name;
    name = JS_ToCString(ctx, argv[0]);
    if (!name)
        return JS_EXCEPTION;
    unsetenv(name);
    JS_FreeCString(ctx, name);
    return JS_UNDEFINED;
}

/* return an object containing the list of the available environment
   variables. */
static JSValue js_std_getenviron(JSContext *ctx, JSValueConst this_val,
                                 int argc, JSValueConst *argv)
{
    char **envp;
    const char *name, *p, *value;
    JSValue obj;
    uint32_t idx;
    size_t name_len;
    JSAtom atom;
    int ret;

    obj = JS_NewObject(ctx);
    if (JS_IsException(obj))
        return JS_EXCEPTION;
    envp = environ;
    for(idx = 0; envp[idx] != NULL; idx++) {
        name = envp[idx];
        p = strchr(name, '=');
        name_len = p - name;
        if (!p)
            continue;
        value = p + 1;
        atom = JS_NewAtomLen(ctx, name, name_len);
        if (atom == JS_ATOM_NULL)
            goto fail;
        ret = JS_DefinePropertyValue(ctx, obj, atom, JS_NewString(ctx, value),
                                     JS_PROP_C_W_E);
        JS_FreeAtom(ctx, atom);
        if (ret < 0)
            goto fail;
    }
    return obj;
 fail:
    JS_FreeValue(ctx, obj);
    return JS_EXCEPTION;
}

static JSValue js_std_gc(JSContext *ctx, JSValueConst this_val,
                         int argc, JSValueConst *argv)
{
    JS_RunGC(JS_GetRuntime(ctx));
    return JS_UNDEFINED;
}

static int interrupt_handler(JSRuntime *rt, void *opaque)
{
    return (os_pending_signals >> SIGINT) & 1;
}

static int get_bool_option(JSContext *ctx, BOOL *pbool,
                           JSValueConst obj,
                           const char *option)
{
    JSValue val;
    val = JS_GetPropertyStr(ctx, obj, option);
    if (JS_IsException(val))
        return -1;
    if (!JS_IsUndefined(val)) {
        *pbool = JS_ToBool(ctx, val);
    }
    JS_FreeValue(ctx, val);
    return 0;
}

static JSValue js_evalScript(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    const char *str;
    size_t len;
    JSValue ret;
    JSValueConst options_obj;
    BOOL backtrace_barrier = FALSE;
    BOOL is_async = FALSE;
    int flags;

    if (argc >= 2) {
        options_obj = argv[1];
        if (get_bool_option(ctx, &backtrace_barrier, options_obj,
                            "backtrace_barrier"))
            return JS_EXCEPTION;
        if (get_bool_option(ctx, &is_async, options_obj,
                            "async"))
            return JS_EXCEPTION;
    }

    str = JS_ToCStringLen(ctx, &len, argv[0]);
    if (!str)
        return JS_EXCEPTION;
    if (!ts->recv_pipe && ++ts->eval_script_recurse == 1) {
        /* install the interrupt handler */
        JS_SetInterruptHandler(JS_GetRuntime(ctx), interrupt_handler, NULL);
    }
    flags = JS_EVAL_TYPE_GLOBAL;
    if (backtrace_barrier)
        flags |= JS_EVAL_FLAG_BACKTRACE_BARRIER;
    if (is_async)
        flags |= JS_EVAL_FLAG_ASYNC;
    ret = JS_Eval(ctx, str, len, "<evalScript>", flags);
    JS_FreeCString(ctx, str);
    if (!ts->recv_pipe && --ts->eval_script_recurse == 0) {
        /* remove the interrupt handler */
        JS_SetInterruptHandler(JS_GetRuntime(ctx), NULL, NULL);
        os_pending_signals &= ~((uint64_t)1 << SIGINT);
        /* convert the uncatchable "interrupted" error into a normal error
           so that it can be caught by the REPL */
        if (JS_IsException(ret))
            JS_SetUncatchableException(ctx, FALSE);
    }
    return ret;
}

static JSClassID js_std_file_class_id;

typedef struct {
    FILE *f;
    BOOL close_in_finalizer;
    BOOL is_popen;
} JSSTDFile;

static void js_std_file_finalizer(JSRuntime *rt, JSValue val)
{
    JSSTDFile *s = JS_GetOpaque(val, js_std_file_class_id);
    if (s) {
        if (s->f && s->close_in_finalizer) {
            if (s->is_popen)
                pclose(s->f);
            else
                fclose(s->f);
        }
        js_free_rt(rt, s);
    }
}

static ssize_t js_get_errno(ssize_t ret)
{
    if (ret == -1)
        ret = -errno;
    return ret;
}

#if USE_NETWORK
/* socket errors: Winsock reports via WSAGetLastError(), not errno */
static ssize_t js_get_sockerrno(ssize_t ret)
{
#if defined(_WIN32)
    if (ret == -1 || ret == (ssize_t)INVALID_SOCKET)
        ret = -WSAGetLastError();
#else
    if (ret == -1)
        ret = -errno;
#endif
    return ret;
}

/* glibc EAI_* macros are negative, Winsock's positive; normalize to a
   negative error code, matching the -errno convention */
static int js_eai_norm(int ret)
{
    return ret < 0 ? ret : -ret;
}
#endif /* USE_NETWORK */

static JSValue js_std_strerror(JSContext *ctx, JSValueConst this_val,
                                     int argc, JSValueConst *argv)
{
    int err;
    if (JS_ToInt32(ctx, &err, argv[0]))
        return JS_EXCEPTION;
#if defined(_WIN32) && USE_NETWORK
    /* the socket API reports Winsock values, which the CRT does not know */
    if (err >= WSABASEERR) {
        wchar_t wbuf[256];
        char buf[countof(wbuf) * 3]; /* worst case UTF-8 expansion */
        int n;
        DWORD len = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                                   NULL, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                                   wbuf, countof(wbuf), NULL);
        while (len > 0 && (wbuf[len - 1] == '\n' || wbuf[len - 1] == '\r' || wbuf[len - 1] == ' '))
            len--;
        n = len > 0 ? WideCharToMultiByte(CP_UTF8, 0, wbuf, len, buf, sizeof(buf), NULL, NULL) : 0;
        if (n > 0)
            return JS_NewStringLen(ctx, buf, n);
    }
#endif
    return JS_NewString(ctx, strerror(err));
}

static JSValue js_std_parseExtJSON(JSContext *ctx, JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    JSValue obj;
    const char *str;
    size_t len;

    str = JS_ToCStringLen(ctx, &len, argv[0]);
    if (!str)
        return JS_EXCEPTION;
    obj = JS_ParseJSON2(ctx, str, len, "<input>", JS_PARSE_JSON_EXT);
    JS_FreeCString(ctx, str);
    return obj;
}

static JSValue js_new_std_file(JSContext *ctx, FILE *f,
                               BOOL close_in_finalizer,
                               BOOL is_popen)
{
    JSSTDFile *s;
    JSValue obj;
    obj = JS_NewObjectClass(ctx, js_std_file_class_id);
    if (JS_IsException(obj))
        return obj;
    s = js_mallocz(ctx, sizeof(*s));
    if (!s) {
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }
    s->close_in_finalizer = close_in_finalizer;
    s->is_popen = is_popen;
    s->f = f;
    JS_SetOpaque(obj, s);
    return obj;
}

static void js_set_error_object(JSContext *ctx, JSValue obj, int err)
{
    if (!JS_IsUndefined(obj)) {
        JS_SetPropertyStr(ctx, obj, "errno", JS_NewInt32(ctx, err));
    }
}

static JSValue js_std_open(JSContext *ctx, JSValueConst this_val,
                           int argc, JSValueConst *argv)
{
    const char *filename, *mode = NULL;
    FILE *f;
    int err;

    filename = JS_ToCString(ctx, argv[0]);
    if (!filename)
        goto fail;
    mode = JS_ToCString(ctx, argv[1]);
    if (!mode)
        goto fail;
    if (mode[strspn(mode, "rwa+b")] != '\0') {
        JS_ThrowTypeError(ctx, "invalid file mode");
        goto fail;
    }

    f = fopen(filename, mode);
    if (!f)
        err = errno;
    else
        err = 0;
    if (argc >= 3)
        js_set_error_object(ctx, argv[2], err);
    JS_FreeCString(ctx, filename);
    JS_FreeCString(ctx, mode);
    if (!f)
        return JS_NULL;
    return js_new_std_file(ctx, f, TRUE, FALSE);
 fail:
    JS_FreeCString(ctx, filename);
    JS_FreeCString(ctx, mode);
    return JS_EXCEPTION;
}

static JSValue js_std_popen(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    const char *filename, *mode = NULL;
    FILE *f;
    int err;

    filename = JS_ToCString(ctx, argv[0]);
    if (!filename)
        goto fail;
    mode = JS_ToCString(ctx, argv[1]);
    if (!mode)
        goto fail;
    if (mode[strspn(mode, "rw")] != '\0') {
        JS_ThrowTypeError(ctx, "invalid file mode");
        goto fail;
    }

    f = popen(filename, mode);
    if (!f)
        err = errno;
    else
        err = 0;
    if (argc >= 3)
        js_set_error_object(ctx, argv[2], err);
    JS_FreeCString(ctx, filename);
    JS_FreeCString(ctx, mode);
    if (!f)
        return JS_NULL;
    return js_new_std_file(ctx, f, TRUE, TRUE);
 fail:
    JS_FreeCString(ctx, filename);
    JS_FreeCString(ctx, mode);
    return JS_EXCEPTION;
}

static JSValue js_std_fdopen(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    const char *mode;
    FILE *f;
    int fd, err;

    if (JS_ToInt32(ctx, &fd, argv[0]))
        return JS_EXCEPTION;
    mode = JS_ToCString(ctx, argv[1]);
    if (!mode)
        goto fail;
    if (mode[strspn(mode, "rwa+")] != '\0') {
        JS_ThrowTypeError(ctx, "invalid file mode");
        goto fail;
    }

    f = fdopen(fd, mode);
    if (!f)
        err = errno;
    else
        err = 0;
    if (argc >= 3)
        js_set_error_object(ctx, argv[2], err);
    JS_FreeCString(ctx, mode);
    if (!f)
        return JS_NULL;
    return js_new_std_file(ctx, f, TRUE, FALSE);
 fail:
    JS_FreeCString(ctx, mode);
    return JS_EXCEPTION;
}

static JSValue js_std_tmpfile(JSContext *ctx, JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    FILE *f;
    f = tmpfile();
    if (argc >= 1)
        js_set_error_object(ctx, argv[0], f ? 0 : errno);
    if (!f)
        return JS_NULL;
    return js_new_std_file(ctx, f, TRUE, FALSE);
}

static JSValue js_std_sprintf(JSContext *ctx, JSValueConst this_val,
                          int argc, JSValueConst *argv)
{
    return js_printf_internal(ctx, argc, argv, NULL);
}

static JSValue js_std_printf(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    return js_printf_internal(ctx, argc, argv, stdout);
}

static FILE *js_std_file_get(JSContext *ctx, JSValueConst obj)
{
    JSSTDFile *s = JS_GetOpaque2(ctx, obj, js_std_file_class_id);
    if (!s)
        return NULL;
    if (!s->f) {
        JS_ThrowTypeError(ctx, "invalid file handle");
        return NULL;
    }
    return s->f;
}

static JSValue js_std_file_puts(JSContext *ctx, JSValueConst this_val,
                                int argc, JSValueConst *argv, int magic)
{
    FILE *f;
    int i;
    const char *str;
    size_t len;

    if (magic == 0) {
        f = stdout;
    } else {
        f = js_std_file_get(ctx, this_val);
        if (!f)
            return JS_EXCEPTION;
    }

    for(i = 0; i < argc; i++) {
        str = JS_ToCStringLen(ctx, &len, argv[i]);
        if (!str)
            return JS_EXCEPTION;
        fwrite(str, 1, len, f);
        JS_FreeCString(ctx, str);
    }
    return JS_UNDEFINED;
}

static JSValue js_std_file_close(JSContext *ctx, JSValueConst this_val,
                                 int argc, JSValueConst *argv)
{
    JSSTDFile *s = JS_GetOpaque2(ctx, this_val, js_std_file_class_id);
    int err;
    if (!s)
        return JS_EXCEPTION;
    if (!s->f)
        return JS_ThrowTypeError(ctx, "invalid file handle");
    if (s->is_popen)
        err = js_get_errno(pclose(s->f));
    else
        err = js_get_errno(fclose(s->f));
    s->f = NULL;
    return JS_NewInt32(ctx, err);
}

static JSValue js_std_file_printf(JSContext *ctx, JSValueConst this_val,
                                  int argc, JSValueConst *argv)
{
    FILE *f = js_std_file_get(ctx, this_val);
    if (!f)
        return JS_EXCEPTION;
    return js_printf_internal(ctx, argc, argv, f);
}

static void js_print_value_write(void *opaque, const char *buf, size_t len)
{
    FILE *fo = opaque;
    fwrite(buf, 1, len, fo);
}

static JSValue js_std_file_printObject(JSContext *ctx, JSValueConst this_val,
                                       int argc, JSValueConst *argv)
{
    JS_PrintValue(ctx, js_print_value_write, stdout, argv[0], NULL);
    return JS_UNDEFINED;
}

/* for testing only */

static void js_sprint_value_write(void *opaque, const char *buf, size_t len)
{
    DynBuf *dbuf = opaque;
    dbuf_put(dbuf, (const uint8_t *)buf, len);
}

static JSValue js_std_file_sprintObject(JSContext *ctx, JSValueConst this_val,
                                       int argc, JSValueConst *argv)
{
    DynBuf dbuf;
    JSValue res;

    dbuf_init2(&dbuf, JS_GetRuntime(ctx), (DynBufReallocFunc *)js_realloc_rt);
    JS_PrintValue(ctx, js_sprint_value_write, &dbuf, argv[0], NULL);
    if (dbuf_error(&dbuf)) {
        res = JS_ThrowOutOfMemory(ctx);
    } else {
        res = JS_NewStringLen(ctx, (const char *)dbuf.buf, dbuf.size);
    }
    dbuf_free(&dbuf);
    return res;
}

static JSValue js_std_file_flush(JSContext *ctx, JSValueConst this_val,
                                 int argc, JSValueConst *argv)
{
    FILE *f = js_std_file_get(ctx, this_val);
    if (!f)
        return JS_EXCEPTION;
    fflush(f);
    return JS_UNDEFINED;
}

static JSValue js_std_file_tell(JSContext *ctx, JSValueConst this_val,
                                int argc, JSValueConst *argv, int is_bigint)
{
    FILE *f = js_std_file_get(ctx, this_val);
    int64_t pos;
    if (!f)
        return JS_EXCEPTION;
#if defined(__linux__) || defined(__GLIBC__)
    pos = ftello(f);
#else
    pos = ftell(f);
#endif
    if (is_bigint)
        return JS_NewBigInt64(ctx, pos);
    else
        return JS_NewInt64(ctx, pos);
}

static JSValue js_std_file_seek(JSContext *ctx, JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    FILE *f = js_std_file_get(ctx, this_val);
    int64_t pos;
    int whence, ret;
    if (!f)
        return JS_EXCEPTION;
    if (JS_ToInt64Ext(ctx, &pos, argv[0]))
        return JS_EXCEPTION;
    if (JS_ToInt32(ctx, &whence, argv[1]))
        return JS_EXCEPTION;
#if defined(__linux__) || defined(__GLIBC__)
    ret = fseeko(f, pos, whence);
#else
    ret = fseek(f, pos, whence);
#endif
    if (ret < 0)
        ret = -errno;
    return JS_NewInt32(ctx, ret);
}

static JSValue js_std_file_eof(JSContext *ctx, JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    FILE *f = js_std_file_get(ctx, this_val);
    if (!f)
        return JS_EXCEPTION;
    return JS_NewBool(ctx, feof(f));
}

static JSValue js_std_file_error(JSContext *ctx, JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    FILE *f = js_std_file_get(ctx, this_val);
    if (!f)
        return JS_EXCEPTION;
    return JS_NewBool(ctx, ferror(f));
}

static JSValue js_std_file_clearerr(JSContext *ctx, JSValueConst this_val,
                                    int argc, JSValueConst *argv)
{
    FILE *f = js_std_file_get(ctx, this_val);
    if (!f)
        return JS_EXCEPTION;
    clearerr(f);
    return JS_UNDEFINED;
}

static JSValue js_std_file_fileno(JSContext *ctx, JSValueConst this_val,
                                  int argc, JSValueConst *argv)
{
    FILE *f = js_std_file_get(ctx, this_val);
    if (!f)
        return JS_EXCEPTION;
    return JS_NewInt32(ctx, fileno(f));
}

static JSValue js_std_file_read_write(JSContext *ctx, JSValueConst this_val,
                                      int argc, JSValueConst *argv, int magic)
{
    FILE *f = js_std_file_get(ctx, this_val);
    uint64_t pos, len;
    size_t size, ret;
    uint8_t *buf;

    if (!f)
        return JS_EXCEPTION;
    if (JS_ToIndex(ctx, &pos, argv[1]))
        return JS_EXCEPTION;
    if (JS_ToIndex(ctx, &len, argv[2]))
        return JS_EXCEPTION;
    buf = JS_GetArrayBuffer(ctx, &size, argv[0]);
    if (!buf)
        return JS_EXCEPTION;
    if (pos + len > size)
        return JS_ThrowRangeError(ctx, "read/write array buffer overflow");
    if (magic)
        ret = fwrite(buf + pos, 1, len, f);
    else
        ret = fread(buf + pos, 1, len, f);
    return JS_NewInt64(ctx, ret);
}

/* XXX: could use less memory and go faster */
static JSValue js_std_file_getline(JSContext *ctx, JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    FILE *f = js_std_file_get(ctx, this_val);
    int c;
    DynBuf dbuf;
    JSValue obj;

    if (!f)
        return JS_EXCEPTION;

    js_std_dbuf_init(ctx, &dbuf);
    for(;;) {
        c = fgetc(f);
        if (c == EOF) {
            if (dbuf.size == 0) {
                /* EOF */
                dbuf_free(&dbuf);
                return JS_NULL;
            } else {
                break;
            }
        }
        if (c == '\n')
            break;
        if (dbuf_putc(&dbuf, c)) {
            dbuf_free(&dbuf);
            return JS_ThrowOutOfMemory(ctx);
        }
    }
    obj = JS_NewStringLen(ctx, (const char *)dbuf.buf, dbuf.size);
    dbuf_free(&dbuf);
    return obj;
}

/* XXX: could use less memory and go faster */
static JSValue js_std_file_readAsString(JSContext *ctx, JSValueConst this_val,
                                        int argc, JSValueConst *argv)
{
    FILE *f = js_std_file_get(ctx, this_val);
    int c;
    DynBuf dbuf;
    JSValue obj;
    uint64_t max_size64;
    size_t max_size;
    JSValueConst max_size_val;

    if (!f)
        return JS_EXCEPTION;

    if (argc >= 1)
        max_size_val = argv[0];
    else
        max_size_val = JS_UNDEFINED;
    max_size = (size_t)-1;
    if (!JS_IsUndefined(max_size_val)) {
        if (JS_ToIndex(ctx, &max_size64, max_size_val))
            return JS_EXCEPTION;
        if (max_size64 < max_size)
            max_size = max_size64;
    }

    js_std_dbuf_init(ctx, &dbuf);
    while (max_size != 0) {
        c = fgetc(f);
        if (c == EOF)
            break;
        if (dbuf_putc(&dbuf, c)) {
            dbuf_free(&dbuf);
            return JS_EXCEPTION;
        }
        max_size--;
    }
    obj = JS_NewStringLen(ctx, (const char *)dbuf.buf, dbuf.size);
    dbuf_free(&dbuf);
    return obj;
}

static JSValue js_std_file_getByte(JSContext *ctx, JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    FILE *f = js_std_file_get(ctx, this_val);
    if (!f)
        return JS_EXCEPTION;
    return JS_NewInt32(ctx, fgetc(f));
}

static JSValue js_std_file_putByte(JSContext *ctx, JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    FILE *f = js_std_file_get(ctx, this_val);
    int c;
    if (!f)
        return JS_EXCEPTION;
    if (JS_ToInt32(ctx, &c, argv[0]))
        return JS_EXCEPTION;
    c = fputc(c, f);
    return JS_NewInt32(ctx, c);
}

/* urlGet */

#define URL_GET_PROGRAM "curl -s -i --"
#define URL_GET_BUF_SIZE 4096

static int http_get_header_line(FILE *f, char *buf, size_t buf_size,
                                DynBuf *dbuf)
{
    int c;
    char *p;

    p = buf;
    for(;;) {
        c = fgetc(f);
        if (c < 0)
            return -1;
        if ((p - buf) < buf_size - 1)
            *p++ = c;
        if (dbuf)
            dbuf_putc(dbuf, c);
        if (c == '\n')
            break;
    }
    *p = '\0';
    return 0;
}

static int http_get_status(const char *buf)
{
    const char *p = buf;
    while (*p != ' ' && *p != '\0')
        p++;
    if (*p != ' ')
        return 0;
    while (*p == ' ')
        p++;
    return atoi(p);
}

static JSValue js_std_urlGet(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    const char *url;
    DynBuf cmd_buf;
    DynBuf data_buf_s, *data_buf = &data_buf_s;
    DynBuf header_buf_s, *header_buf = &header_buf_s;
    char *buf;
    size_t i, len;
    int status;
    JSValue response = JS_UNDEFINED, ret_obj;
    JSValueConst options_obj;
    FILE *f;
    BOOL binary_flag, full_flag;

    url = JS_ToCString(ctx, argv[0]);
    if (!url)
        return JS_EXCEPTION;

    binary_flag = FALSE;
    full_flag = FALSE;

    if (argc >= 2) {
        options_obj = argv[1];

        if (get_bool_option(ctx, &binary_flag, options_obj, "binary"))
            goto fail_obj;

        if (get_bool_option(ctx, &full_flag, options_obj, "full")) {
        fail_obj:
            JS_FreeCString(ctx, url);
            return JS_EXCEPTION;
        }
    }

    js_std_dbuf_init(ctx, &cmd_buf);
    dbuf_printf(&cmd_buf, "%s '", URL_GET_PROGRAM);
    for(i = 0; url[i] != '\0'; i++) {
        unsigned char c = url[i];
        switch (c) {
        case '\'':
            /* shell single quoted string does not support \' */
            dbuf_putstr(&cmd_buf, "'\\''");
            break;
        case '[': case ']': case '{': case '}': case '\\':
            /* prevent interpretation by curl as range or set specification */
            dbuf_putc(&cmd_buf, '\\');
            /* FALLTHROUGH */
        default:
            dbuf_putc(&cmd_buf, c);
            break;
        }
    }
    JS_FreeCString(ctx, url);
    dbuf_putstr(&cmd_buf, "'");
    dbuf_putc(&cmd_buf, '\0');
    if (dbuf_error(&cmd_buf)) {
        dbuf_free(&cmd_buf);
        return JS_EXCEPTION;
    }
    //    printf("%s\n", (char *)cmd_buf.buf);
    f = popen((char *)cmd_buf.buf, "r");
    dbuf_free(&cmd_buf);
    if (!f) {
        return JS_ThrowTypeError(ctx, "could not start curl");
    }

    js_std_dbuf_init(ctx, data_buf);
    js_std_dbuf_init(ctx, header_buf);

    buf = js_malloc(ctx, URL_GET_BUF_SIZE);
    if (!buf)
        goto fail;

    /* get the HTTP status */
    if (http_get_header_line(f, buf, URL_GET_BUF_SIZE, NULL) < 0) {
        status = 0;
        goto bad_header;
    }
    status = http_get_status(buf);
    if (!full_flag && !(status >= 200 && status <= 299)) {
        goto bad_header;
    }

    /* wait until there is an empty line */
    for(;;) {
        if (http_get_header_line(f, buf, URL_GET_BUF_SIZE, header_buf) < 0) {
        bad_header:
            response = JS_NULL;
            goto done;
        }
        if (!strcmp(buf, "\r\n"))
            break;
    }
    if (dbuf_error(header_buf))
        goto fail;
    header_buf->size -= 2; /* remove the trailing CRLF */

    /* download the data */
    for(;;) {
        len = fread(buf, 1, URL_GET_BUF_SIZE, f);
        if (len == 0)
            break;
        dbuf_put(data_buf, (uint8_t *)buf, len);
    }
    if (dbuf_error(data_buf))
        goto fail;
    if (binary_flag) {
        response = JS_NewArrayBufferCopy(ctx,
                                         data_buf->buf, data_buf->size);
    } else {
        response = JS_NewStringLen(ctx, (char *)data_buf->buf, data_buf->size);
    }
    if (JS_IsException(response))
        goto fail;
 done:
    js_free(ctx, buf);
    buf = NULL;
    pclose(f);
    f = NULL;
    dbuf_free(data_buf);
    data_buf = NULL;

    if (full_flag) {
        ret_obj = JS_NewObject(ctx);
        if (JS_IsException(ret_obj))
            goto fail;
        JS_DefinePropertyValueStr(ctx, ret_obj, "response",
                                  response,
                                  JS_PROP_C_W_E);
        if (!JS_IsNull(response)) {
            JS_DefinePropertyValueStr(ctx, ret_obj, "responseHeaders",
                                      JS_NewStringLen(ctx, (char *)header_buf->buf,
                                                      header_buf->size),
                                      JS_PROP_C_W_E);
            JS_DefinePropertyValueStr(ctx, ret_obj, "status",
                                      JS_NewInt32(ctx, status),
                                      JS_PROP_C_W_E);
        }
    } else {
        ret_obj = response;
    }
    dbuf_free(header_buf);
    return ret_obj;
 fail:
    if (f)
        pclose(f);
    js_free(ctx, buf);
    if (data_buf)
        dbuf_free(data_buf);
    if (header_buf)
        dbuf_free(header_buf);
    JS_FreeValue(ctx, response);
    return JS_EXCEPTION;
}

static JSClassDef js_std_file_class = {
    "FILE",
    .finalizer = js_std_file_finalizer,
};

static const JSCFunctionListEntry js_std_error_props[] = {
    /* various errno values */
#define DEF(x) JS_PROP_INT32_DEF(#x, x, JS_PROP_CONFIGURABLE )
    DEF(EINVAL),
    DEF(EIO),
    DEF(EACCES),
    DEF(EEXIST),
    DEF(ENOSPC),
    DEF(ENOSYS),
    DEF(EBUSY),
    DEF(ENOENT),
    DEF(EPERM),
    DEF(EPIPE),
    DEF(EBADF),
    DEF(ECANCELED),
    DEF(ENOMEM),
    DEF(EMFILE),
    DEF(EINTR),
#if USE_NETWORK
    /* socket errors. The socket API reports Winsock values on Windows, so the
       BSD names carry them there and the WSAE* names are exported as well */
#if defined(_WIN32)
#define SOCK_ERRNO(x) JS_PROP_INT32_DEF(#x, WSA##x, JS_PROP_CONFIGURABLE), \
                      DEF(WSA##x)
    /* no WSAEAGAIN: the socket API reports WSAEWOULDBLOCK. EINVAL keeps its
       CRT value, the socket API reports WSAEINVAL instead */
    JS_PROP_INT32_DEF("EAGAIN", WSAEWOULDBLOCK, JS_PROP_CONFIGURABLE),
    DEF(WSAEINVAL),
#else
    /* the argument is stringized here, before it gets macro-expanded: routed
       through DEF(x) the parameter would expand first (e.g. EAGAIN -> 11) and
       the property name would end up being the numeric value */
#define SOCK_ERRNO(x) JS_PROP_INT32_DEF(#x, x, JS_PROP_CONFIGURABLE)
    SOCK_ERRNO(EAGAIN),
#endif
    SOCK_ERRNO(EWOULDBLOCK),
    SOCK_ERRNO(EINPROGRESS),
    SOCK_ERRNO(ECONNREFUSED),
    SOCK_ERRNO(ECONNRESET),
    SOCK_ERRNO(ECONNABORTED),
    SOCK_ERRNO(ETIMEDOUT),
    SOCK_ERRNO(EADDRINUSE),
    SOCK_ERRNO(EADDRNOTAVAIL),
    SOCK_ERRNO(ENOTCONN),
    SOCK_ERRNO(ENOTSOCK),
    SOCK_ERRNO(ENETUNREACH),
    SOCK_ERRNO(ENETDOWN),
    SOCK_ERRNO(EHOSTUNREACH),
    SOCK_ERRNO(EOPNOTSUPP),
    SOCK_ERRNO(ESHUTDOWN),
    SOCK_ERRNO(EMSGSIZE),
    SOCK_ERRNO(EISCONN),
    SOCK_ERRNO(EALREADY),
    SOCK_ERRNO(EAFNOSUPPORT),
    SOCK_ERRNO(EPROTONOSUPPORT),
    SOCK_ERRNO(ENOPROTOOPT),
    SOCK_ERRNO(ENOBUFS),
    SOCK_ERRNO(EFAULT),
#undef SOCK_ERRNO
#endif
#undef DEF
};

static const JSCFunctionListEntry js_std_funcs[] = {
    JS_CFUNC_DEF("exit", 1, js_std_exit ),
    JS_CFUNC_DEF("gc", 0, js_std_gc ),
    JS_CFUNC_DEF("evalScript", 1, js_evalScript ),
    JS_CFUNC_DEF("loadScript", 1, js_loadScript ),
    JS_CFUNC_DEF("getenv", 1, js_std_getenv ),
    JS_CFUNC_DEF("setenv", 2, js_std_setenv ),
    JS_CFUNC_DEF("unsetenv", 1, js_std_unsetenv ),
    JS_CFUNC_DEF("getenviron", 1, js_std_getenviron ),
    JS_CFUNC_DEF("urlGet", 1, js_std_urlGet ),
    JS_CFUNC_DEF("loadFile", 1, js_std_loadFile ),
    JS_CFUNC_DEF("strerror", 1, js_std_strerror ),
    JS_CFUNC_DEF("parseExtJSON", 1, js_std_parseExtJSON ),

    /* FILE I/O */
    JS_CFUNC_DEF("open", 2, js_std_open ),
    JS_CFUNC_DEF("popen", 2, js_std_popen ),
    JS_CFUNC_DEF("fdopen", 2, js_std_fdopen ),
    JS_CFUNC_DEF("tmpfile", 0, js_std_tmpfile ),
    JS_CFUNC_MAGIC_DEF("puts", 1, js_std_file_puts, 0 ),
    JS_CFUNC_DEF("printf", 1, js_std_printf ),
    JS_CFUNC_DEF("sprintf", 1, js_std_sprintf ),
    JS_PROP_INT32_DEF("SEEK_SET", SEEK_SET, JS_PROP_CONFIGURABLE ),
    JS_PROP_INT32_DEF("SEEK_CUR", SEEK_CUR, JS_PROP_CONFIGURABLE ),
    JS_PROP_INT32_DEF("SEEK_END", SEEK_END, JS_PROP_CONFIGURABLE ),
    JS_OBJECT_DEF("Error", js_std_error_props, countof(js_std_error_props), JS_PROP_CONFIGURABLE),
    JS_CFUNC_DEF("__printObject", 1, js_std_file_printObject ),
    JS_CFUNC_DEF("__sprintObject", 1, js_std_file_sprintObject ),
};

static const JSCFunctionListEntry js_std_file_proto_funcs[] = {
    JS_CFUNC_DEF("close", 0, js_std_file_close ),
    JS_CFUNC_MAGIC_DEF("puts", 1, js_std_file_puts, 1 ),
    JS_CFUNC_DEF("printf", 1, js_std_file_printf ),
    JS_CFUNC_DEF("flush", 0, js_std_file_flush ),
    JS_CFUNC_MAGIC_DEF("tell", 0, js_std_file_tell, 0 ),
    JS_CFUNC_MAGIC_DEF("tello", 0, js_std_file_tell, 1 ),
    JS_CFUNC_DEF("seek", 2, js_std_file_seek ),
    JS_CFUNC_DEF("eof", 0, js_std_file_eof ),
    JS_CFUNC_DEF("fileno", 0, js_std_file_fileno ),
    JS_CFUNC_DEF("error", 0, js_std_file_error ),
    JS_CFUNC_DEF("clearerr", 0, js_std_file_clearerr ),
    JS_CFUNC_MAGIC_DEF("read", 3, js_std_file_read_write, 0 ),
    JS_CFUNC_MAGIC_DEF("write", 3, js_std_file_read_write, 1 ),
    JS_CFUNC_DEF("getline", 0, js_std_file_getline ),
    JS_CFUNC_DEF("readAsString", 0, js_std_file_readAsString ),
    JS_CFUNC_DEF("getByte", 0, js_std_file_getByte ),
    JS_CFUNC_DEF("putByte", 1, js_std_file_putByte ),
    /* setvbuf, ...  */
};

static int js_std_init(JSContext *ctx, JSModuleDef *m)
{
    JSValue proto;

    /* FILE class */
    /* the class ID is created once */
    JS_NewClassID(&js_std_file_class_id);
    /* the class is created once per runtime */
    JS_NewClass(JS_GetRuntime(ctx), js_std_file_class_id, &js_std_file_class);
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(ctx, proto, js_std_file_proto_funcs,
                               countof(js_std_file_proto_funcs));
    JS_SetClassProto(ctx, js_std_file_class_id, proto);

    JS_SetModuleExportList(ctx, m, js_std_funcs,
                           countof(js_std_funcs));
    JS_SetModuleExport(ctx, m, "in", js_new_std_file(ctx, stdin, FALSE, FALSE));
    JS_SetModuleExport(ctx, m, "out", js_new_std_file(ctx, stdout, FALSE, FALSE));
    JS_SetModuleExport(ctx, m, "err", js_new_std_file(ctx, stderr, FALSE, FALSE));
    return 0;
}

JSModuleDef *js_init_module_std(JSContext *ctx, const char *module_name)
{
    JSModuleDef *m;
    m = JS_NewCModule(ctx, module_name, js_std_init);
    if (!m)
        return NULL;
    JS_AddModuleExportList(ctx, m, js_std_funcs, countof(js_std_funcs));
    JS_AddModuleExport(ctx, m, "in");
    JS_AddModuleExport(ctx, m, "out");
    JS_AddModuleExport(ctx, m, "err");
    return m;
}

/**********************************************************/
/* 'os' object */

static JSValue js_os_open(JSContext *ctx, JSValueConst this_val,
                          int argc, JSValueConst *argv)
{
    const char *filename;
    int flags, mode, ret;

    filename = JS_ToCString(ctx, argv[0]);
    if (!filename)
        return JS_EXCEPTION;
    if (JS_ToInt32(ctx, &flags, argv[1]))
        goto fail;
    if (argc >= 3 && !JS_IsUndefined(argv[2])) {
        if (JS_ToInt32(ctx, &mode, argv[2])) {
        fail:
            JS_FreeCString(ctx, filename);
            return JS_EXCEPTION;
        }
    } else {
        mode = 0666;
    }
#if defined(_WIN32)
    /* force binary mode by default */
    if (!(flags & O_TEXT))
        flags |= O_BINARY;
#endif
    ret = js_get_errno(open(filename, flags, mode));
    JS_FreeCString(ctx, filename);
    return JS_NewInt32(ctx, ret);
}

static JSValue js_os_close(JSContext *ctx, JSValueConst this_val,
                           int argc, JSValueConst *argv)
{
    int64_t handle;
    int ret;
    if (JS_ToInt64(ctx, &handle, argv[0]))
        return JS_EXCEPTION;
#if USE_NETWORK
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    if (js_os_sock_lookup(ts, (intptr_t)handle)) {
        /* a socket owned by this runtime: cancel pending operations, close
           the OS handle and drop the registry entry */
        js_os_sock_cancel(ctx, (intptr_t)handle);
        js_sock_close((intptr_t)handle);
        js_os_sock_unregister(rt, (intptr_t)handle);
        return JS_NewInt32(ctx, 0);
    }
#endif
    /* a CRT fd is an int: reject out-of-range values instead of truncating */
    if (handle < 0 || handle > INT_MAX)
        return JS_NewInt32(ctx, -EBADF);
    ret = js_get_errno(close((int)handle));
    return JS_NewInt32(ctx, ret);
}

static JSValue js_os_seek(JSContext *ctx, JSValueConst this_val,
                          int argc, JSValueConst *argv)
{
    int fd, whence;
    int64_t pos, ret;
    BOOL is_bigint;

    if (JS_ToInt32(ctx, &fd, argv[0]))
        return JS_EXCEPTION;
    is_bigint = JS_IsBigInt(ctx, argv[1]);
    if (JS_ToInt64Ext(ctx, &pos, argv[1]))
        return JS_EXCEPTION;
    if (JS_ToInt32(ctx, &whence, argv[2]))
        return JS_EXCEPTION;
    ret = lseek(fd, pos, whence);
    if (ret == -1)
        ret = -errno;
    if (is_bigint)
        return JS_NewBigInt64(ctx, ret);
    else
        return JS_NewInt64(ctx, ret);
}

static JSValue js_os_read_write(JSContext *ctx, JSValueConst this_val,
                                int argc, JSValueConst *argv, int magic)
{
    int fd;
    uint64_t pos, len;
    size_t size;
    ssize_t ret;
    uint8_t *buf;

    if (JS_ToInt32(ctx, &fd, argv[0]))
        return JS_EXCEPTION;
    if (JS_ToIndex(ctx, &pos, argv[2]))
        return JS_EXCEPTION;
    if (JS_ToIndex(ctx, &len, argv[3]))
        return JS_EXCEPTION;
    buf = JS_GetArrayBuffer(ctx, &size, argv[1]);
    if (!buf)
        return JS_EXCEPTION;
    if (pos + len > size)
        return JS_ThrowRangeError(ctx, "read/write array buffer overflow");
    if (magic) {
        ret = js_get_errno(write(fd, buf + pos, len));
    } else {
#if defined(_WIN32)
        JSThreadState *ts = JS_GetRuntimeOpaque(JS_GetRuntime(ctx));
        if (fd == 0 && ts->stdin_state)
            ret = js_stdin_read(ts, buf + pos, (size_t)len);
        else
#endif
            ret = js_get_errno(read(fd, buf + pos, len));
    }
    return JS_NewInt64(ctx, ret);
}

static JSValue js_os_isatty(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    int fd;
    if (JS_ToInt32(ctx, &fd, argv[0]))
        return JS_EXCEPTION;
    return JS_NewBool(ctx, isatty(fd));
}

#if defined(_WIN32)
static JSValue js_os_ttyGetWinSize(JSContext *ctx, JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    int fd;
    HANDLE handle;
    CONSOLE_SCREEN_BUFFER_INFO info;
    JSValue obj;

    if (JS_ToInt32(ctx, &fd, argv[0]))
        return JS_EXCEPTION;
    handle = (HANDLE)_get_osfhandle(fd);

    if (!GetConsoleScreenBufferInfo(handle, &info))
        return JS_NULL;
    obj = JS_NewArray(ctx);
    if (JS_IsException(obj))
        return obj;
    JS_DefinePropertyValueUint32(ctx, obj, 0, JS_NewInt32(ctx, info.dwSize.X), JS_PROP_C_W_E);
    JS_DefinePropertyValueUint32(ctx, obj, 1, JS_NewInt32(ctx, info.dwSize.Y), JS_PROP_C_W_E);
    return obj;
}

/* Windows 10 built-in VT100 emulation */
#define __ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#define __ENABLE_VIRTUAL_TERMINAL_INPUT 0x0200

static JSValue js_os_ttySetRaw(JSContext *ctx, JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    int fd;
    HANDLE handle;

    if (JS_ToInt32(ctx, &fd, argv[0]))
        return JS_EXCEPTION;
    handle = (HANDLE)_get_osfhandle(fd);
    SetConsoleMode(handle, ENABLE_WINDOW_INPUT | __ENABLE_VIRTUAL_TERMINAL_INPUT);
    _setmode(fd, _O_BINARY);
    if (fd == 0) {
        handle = (HANDLE)_get_osfhandle(1); /* corresponding output */
        SetConsoleMode(handle, ENABLE_PROCESSED_OUTPUT | ENABLE_WRAP_AT_EOL_OUTPUT | __ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    }
    return JS_UNDEFINED;
}
#else
static JSValue js_os_ttyGetWinSize(JSContext *ctx, JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    int fd;
    struct winsize ws;
    JSValue obj;

    if (JS_ToInt32(ctx, &fd, argv[0]))
        return JS_EXCEPTION;
    if (ioctl(fd, TIOCGWINSZ, &ws) == 0 &&
        ws.ws_col >= 4 && ws.ws_row >= 4) {
        obj = JS_NewArray(ctx);
        if (JS_IsException(obj))
            return obj;
        JS_DefinePropertyValueUint32(ctx, obj, 0, JS_NewInt32(ctx, ws.ws_col), JS_PROP_C_W_E);
        JS_DefinePropertyValueUint32(ctx, obj, 1, JS_NewInt32(ctx, ws.ws_row), JS_PROP_C_W_E);
        return obj;
    } else {
        return JS_NULL;
    }
}

static struct termios oldtty;

static void term_exit(void)
{
    tcsetattr(0, TCSANOW, &oldtty);
}

/* XXX: should add a way to go back to normal mode */
static JSValue js_os_ttySetRaw(JSContext *ctx, JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    struct termios tty;
    int fd;

    if (JS_ToInt32(ctx, &fd, argv[0]))
        return JS_EXCEPTION;

    memset(&tty, 0, sizeof(tty));
    tcgetattr(fd, &tty);
    oldtty = tty;

    tty.c_iflag &= ~(IGNBRK|BRKINT|PARMRK|ISTRIP
                          |INLCR|IGNCR|ICRNL|IXON);
    tty.c_oflag |= OPOST;
    tty.c_lflag &= ~(ECHO|ECHONL|ICANON|IEXTEN);
    tty.c_cflag &= ~(CSIZE|PARENB);
    tty.c_cflag |= CS8;
    tty.c_cc[VMIN] = 1;
    tty.c_cc[VTIME] = 0;

    tcsetattr(fd, TCSANOW, &tty);

    atexit(term_exit);
    return JS_UNDEFINED;
}

#endif /* !_WIN32 */

static JSValue js_os_remove(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    const char *filename;
    int ret;

    filename = JS_ToCString(ctx, argv[0]);
    if (!filename)
        return JS_EXCEPTION;
#if defined(_WIN32)
    {
        struct stat st;
        if (stat(filename, &st) == 0 && S_ISDIR(st.st_mode)) {
            ret = rmdir(filename);
        } else {
            ret = unlink(filename);
        }
    }
#else
    ret = remove(filename);
#endif
    ret = js_get_errno(ret);
    JS_FreeCString(ctx, filename);
    return JS_NewInt32(ctx, ret);
}

static JSValue js_os_rename(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    const char *oldpath, *newpath;
    int ret;

    oldpath = JS_ToCString(ctx, argv[0]);
    if (!oldpath)
        return JS_EXCEPTION;
    newpath = JS_ToCString(ctx, argv[1]);
    if (!newpath) {
        JS_FreeCString(ctx, oldpath);
        return JS_EXCEPTION;
    }
    ret = js_get_errno(rename(oldpath, newpath));
    JS_FreeCString(ctx, oldpath);
    JS_FreeCString(ctx, newpath);
    return JS_NewInt32(ctx, ret);
}

static BOOL is_main_thread(JSRuntime *rt)
{
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    return !ts->recv_pipe;
}

static JSOSRWHandler *find_rh(JSThreadState *ts, int fd)
{
    JSOSRWHandler *rh;
    struct list_head *el;

    list_for_each(el, &ts->os_rw_handlers) {
        rh = list_entry(el, JSOSRWHandler, link);
        if (rh->fd == fd)
            return rh;
    }
    return NULL;
}

static void free_rw_handler(JSRuntime *rt, JSOSRWHandler *rh)
{
    int i;
    list_del(&rh->link);
    for(i = 0; i < 2; i++) {
        JS_FreeValueRT(rt, rh->rw_func[i]);
    }
    js_free_rt(rt, rh);
}

#if USE_NETWORK
/* call a promise resolve/reject function with one argument. Reactions run as
   jobs, so no user code executes during the call */
static void js_call_settle(JSContext *ctx, JSValueConst func, JSValueConst val)
{
    JSValue ret, func1;
    /* 'func' might be destroyed when calling itself, so must take extra care */
    func1 = JS_DupValue(ctx, func);
    ret = JS_Call(ctx, func1, JS_UNDEFINED, 1, &val);
    JS_FreeValue(ctx, func1);
    if (JS_IsException(ret))
        js_std_dump_error(ctx);
    else
        JS_FreeValue(ctx, ret);
}

/* make a freshly created or accepted socket non-blocking for the async
   operations, and keep send() from raising SIGPIPE where a socket option
   exists. Returns 0 on success, -errno on error */
static int js_sock_setup(intptr_t fd)
{
#if defined(_WIN32)
    u_long mode = 1;
    if (ioctlsocket(JS_SOCK(fd), FIONBIO, &mode) == SOCKET_ERROR)
        return -WSAGetLastError();
#else
    int flags = fcntl((int)fd, F_GETFL, 0);
    if (flags < 0)
        return -errno;
    if (fcntl((int)fd, F_SETFL, flags | O_NONBLOCK) < 0)
        return -errno;
#ifdef SO_NOSIGPIPE
    {
        int on = 1;
        if (setsockopt((int)fd, SOL_SOCKET, SO_NOSIGPIPE, (const char *)&on, sizeof(on)) < 0)
            return -errno;
    }
#endif
#endif
    return 0;
}

/* close an OS socket handle (Winsock SOCKET vs POSIX fd) */
static void js_sock_close(intptr_t handle)
{
#if defined(_WIN32)
    closesocket(JS_SOCK(handle));
#else
    close((int)handle);
#endif
}

/* registry of live sockets owned by this runtime; membership is the
   authoritative test distinguishing a socket from a CRT fd in os.close() */
static int js_os_sock_register(JSRuntime *rt, intptr_t handle)
{
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    JSOSockHandle *h = js_mallocz_rt(rt, sizeof(*h));
    if (!h)
        return -1;
    h->handle = handle;
    list_add_tail(&h->link, &ts->os_sock_handles);
    return 0;
}

static JSOSockHandle *js_os_sock_lookup(JSThreadState *ts, intptr_t handle)
{
    struct list_head *el;
    list_for_each(el, &ts->os_sock_handles) {
        JSOSockHandle *h = list_entry(el, JSOSockHandle, link);
        if (h->handle == handle)
            return h;
    }
    return NULL;
}

/* remove the registry entry (does not close the handle) */
static void js_os_sock_unregister(JSRuntime *rt, intptr_t handle)
{
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    JSOSockHandle *h = js_os_sock_lookup(ts, handle);
    if (h) {
        list_del(&h->link);
        js_free_rt(rt, h);
    }
}

/* unlink and free a pending operation; does not close the socket */
static void free_sock_handler(JSRuntime *rt, JSOSSockHandler *sh)
{
    list_del(&sh->link);
    JS_FreeValueRT(rt, sh->bufval);
    JS_FreeValueRT(rt, sh->resolve);
    JS_FreeValueRT(rt, sh->reject);
    js_free_rt(rt, sh);
}

/* reject and remove all pending async operations on sockfd */
static void js_os_sock_cancel(JSContext *ctx, intptr_t sockfd)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    struct list_head *el, *el1;
    JSValue errval = JS_NewInt32(ctx, -ECANCELED);

    list_for_each_safe(el, el1, &ts->os_sock_handlers) {
        JSOSSockHandler *sh = list_entry(el, JSOSSockHandler, link);
        if (sh->sockfd != sockfd)
            continue;
        js_call_settle(ctx, sh->reject, errval);
        free_sock_handler(rt, sh);
    }
    JS_FreeValue(ctx, errval);
}
#endif /* USE_NETWORK */

static JSValue js_os_setReadHandler(JSContext *ctx, JSValueConst this_val,
                                    int argc, JSValueConst *argv, int magic)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    JSOSRWHandler *rh;
    int fd;
    JSValueConst func;

    if (JS_ToInt32(ctx, &fd, argv[0]))
        return JS_EXCEPTION;
    func = argv[1];
    if (JS_IsNull(func)) {
        rh = find_rh(ts, fd);
        if (rh) {
            JS_FreeValue(ctx, rh->rw_func[magic]);
            rh->rw_func[magic] = JS_NULL;
            if (JS_IsNull(rh->rw_func[0]) &&
                JS_IsNull(rh->rw_func[1])) {
                /* remove the entry */
                free_rw_handler(JS_GetRuntime(ctx), rh);
            }
        }
    } else {
        if (!JS_IsFunction(ctx, func))
            return JS_ThrowTypeError(ctx, "not a function");
        rh = find_rh(ts, fd);
        if (!rh) {
            rh = js_mallocz(ctx, sizeof(*rh));
            if (!rh)
                return JS_EXCEPTION;
            rh->fd = fd;
            rh->rw_func[0] = JS_NULL;
            rh->rw_func[1] = JS_NULL;
            list_add_tail(&rh->link, &ts->os_rw_handlers);
        }
        JS_FreeValue(ctx, rh->rw_func[magic]);
        rh->rw_func[magic] = JS_DupValue(ctx, func);
#if defined(_WIN32)
        /* stdin is not a socket: start the helper thread so WSAPoll can wait
           on its waker and os.read(0) can drain the buffered input */
        if (fd == 0 && magic == 0 && js_stdin_start(ts)) {
            JS_FreeValue(ctx, rh->rw_func[magic]);
            rh->rw_func[magic] = JS_NULL;
            /* an entry without handlers would keep the event loop alive */
            if (JS_IsNull(rh->rw_func[0]) && JS_IsNull(rh->rw_func[1]))
                free_rw_handler(rt, rh);
            return JS_ThrowInternalError(ctx, "unable to start stdin reader");
        }
#endif
    }
    return JS_UNDEFINED;
}

static JSOSSignalHandler *find_sh(JSThreadState *ts, int sig_num)
{
    JSOSSignalHandler *sh;
    struct list_head *el;
    list_for_each(el, &ts->os_signal_handlers) {
        sh = list_entry(el, JSOSSignalHandler, link);
        if (sh->sig_num == sig_num)
            return sh;
    }
    return NULL;
}

static void free_sh(JSRuntime *rt, JSOSSignalHandler *sh)
{
    list_del(&sh->link);
    JS_FreeValueRT(rt, sh->func);
    js_free_rt(rt, sh);
}

static void os_signal_handler(int sig_num)
{
    os_pending_signals |= ((uint64_t)1 << sig_num);
}

#if defined(_WIN32)
typedef void (*sighandler_t)(int sig_num);
#endif

static JSValue js_os_signal(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    JSOSSignalHandler *sh;
    uint32_t sig_num;
    JSValueConst func;
    sighandler_t handler;

    if (!is_main_thread(rt))
        return JS_ThrowTypeError(ctx, "signal handler can only be set in the main thread");

    if (JS_ToUint32(ctx, &sig_num, argv[0]))
        return JS_EXCEPTION;
    if (sig_num >= 64)
        return JS_ThrowRangeError(ctx, "invalid signal number");
    func = argv[1];
    /* func = null: SIG_DFL, func = undefined, SIG_IGN */
    if (JS_IsNull(func) || JS_IsUndefined(func)) {
        sh = find_sh(ts, sig_num);
        if (sh) {
            free_sh(JS_GetRuntime(ctx), sh);
        }
        if (JS_IsNull(func))
            handler = SIG_DFL;
        else
            handler = SIG_IGN;
        signal(sig_num, handler);
    } else {
        if (!JS_IsFunction(ctx, func))
            return JS_ThrowTypeError(ctx, "not a function");
        sh = find_sh(ts, sig_num);
        if (!sh) {
            sh = js_mallocz(ctx, sizeof(*sh));
            if (!sh)
                return JS_EXCEPTION;
            sh->sig_num = sig_num;
            list_add_tail(&sh->link, &ts->os_signal_handlers);
        }
        JS_FreeValue(ctx, sh->func);
        sh->func = JS_DupValue(ctx, func);
        signal(sig_num, os_signal_handler);
    }
    return JS_UNDEFINED;
}

#if defined(__linux__) || defined(__APPLE__)
static int64_t get_time_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (ts.tv_nsec / 1000000);
}

static int64_t get_time_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}
#else
/* more portable, but does not work if the date is updated */
static int64_t get_time_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000 + (tv.tv_usec / 1000);
}

static int64_t get_time_ns(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000000000 + (tv.tv_usec * 1000);
}
#endif

static JSValue js_os_now(JSContext *ctx, JSValue this_val,
                         int argc, JSValue *argv)
{
    return JS_NewFloat64(ctx, (double)get_time_ns() / 1e6);
}

static void free_timer(JSRuntime *rt, JSOSTimer *th)
{
    list_del(&th->link);
    JS_FreeValueRT(rt, th->func);
    js_free_rt(rt, th);
}

static JSValue js_os_setTimeout(JSContext *ctx, JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    int64_t delay;
    JSValueConst func;
    JSOSTimer *th;

    func = argv[0];
    if (!JS_IsFunction(ctx, func))
        return JS_ThrowTypeError(ctx, "not a function");
    if (JS_ToInt64(ctx, &delay, argv[1]))
        return JS_EXCEPTION;
    th = js_mallocz(ctx, sizeof(*th));
    if (!th)
        return JS_EXCEPTION;
    th->timer_id = ts->next_timer_id;
    if (ts->next_timer_id == INT32_MAX)
        ts->next_timer_id = 1;
    else
        ts->next_timer_id++;
    th->timeout = get_time_ms() + delay;
    th->func = JS_DupValue(ctx, func);
    list_add_tail(&th->link, &ts->os_timers);
    return JS_NewInt32(ctx, th->timer_id);
}

static JSOSTimer *find_timer_by_id(JSThreadState *ts, int timer_id)
{
    struct list_head *el;
    if (timer_id <= 0)
        return NULL;
    list_for_each(el, &ts->os_timers) {
        JSOSTimer *th = list_entry(el, JSOSTimer, link);
        if (th->timer_id == timer_id)
            return th;
    }
    return NULL;
}

static JSValue js_os_clearTimeout(JSContext *ctx, JSValueConst this_val,
                                  int argc, JSValueConst *argv)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    JSOSTimer *th;
    int timer_id;

    if (JS_ToInt32(ctx, &timer_id, argv[0]))
        return JS_EXCEPTION;
    th = find_timer_by_id(ts, timer_id);
    if (!th)
        return JS_UNDEFINED;
    free_timer(rt, th);
    return JS_UNDEFINED;
}

/* return a promise */
static JSValue js_os_sleepAsync(JSContext *ctx, JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    int64_t delay;
    JSOSTimer *th;
    JSValue promise, resolving_funcs[2];

    if (JS_ToInt64(ctx, &delay, argv[0]))
        return JS_EXCEPTION;
    promise = JS_NewPromiseCapability(ctx, resolving_funcs);
    if (JS_IsException(promise))
        return JS_EXCEPTION;

    th = js_mallocz(ctx, sizeof(*th));
    if (!th) {
        JS_FreeValue(ctx, promise);
        JS_FreeValue(ctx, resolving_funcs[0]);
        JS_FreeValue(ctx, resolving_funcs[1]);
        return JS_EXCEPTION;
    }
    th->timer_id = -1;
    th->timeout = get_time_ms() + delay;
    th->func = JS_DupValue(ctx, resolving_funcs[0]);
    list_add_tail(&th->link, &ts->os_timers);
    JS_FreeValue(ctx, resolving_funcs[0]);
    JS_FreeValue(ctx, resolving_funcs[1]);
    return promise;
}

static void call_handler(JSContext *ctx, JSValueConst func)
{
    JSValue ret, func1;
    /* 'func' might be destroyed when calling itself (if it frees the
       handler), so must take extra care */
    func1 = JS_DupValue(ctx, func);
    ret = JS_Call(ctx, func1, JS_UNDEFINED, 0, NULL);
    JS_FreeValue(ctx, func1);
    if (JS_IsException(ret))
        js_std_dump_error(ctx);
    JS_FreeValue(ctx, ret);
}

#ifdef USE_WORKER

#ifdef _WIN32

/* Win has no socketpair(): emulate it with a connected non-blocking loopback
   TCP pair. Used by wakers (so they can be waited on by WSAPoll) and by
   os.socketpair(). Returns 0 on success, -1 on error. */
static int js_win_loopback_pair(SOCKET pair[2])
{
    SOCKET lst = INVALID_SOCKET, a = INVALID_SOCKET, b = INVALID_SOCKET;
    struct sockaddr_in addr;
    int addrlen = sizeof(addr);
    u_long mode = 1;

    pair[0] = pair[1] = INVALID_SOCKET;
    lst = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (lst == INVALID_SOCKET)
        goto fail;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(lst, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR)
        goto fail;
    if (getsockname(lst, (struct sockaddr *)&addr, &addrlen) == SOCKET_ERROR)
        goto fail;
    if (listen(lst, 1) == SOCKET_ERROR)
        goto fail;
    a = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (a == INVALID_SOCKET)
        goto fail;
    if (connect(a, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR)
        goto fail;
    b = accept(lst, NULL, NULL);
    if (b == INVALID_SOCKET)
        goto fail;
    closesocket(lst);
    lst = INVALID_SOCKET;
    if (ioctlsocket(a, FIONBIO, &mode) == SOCKET_ERROR)
        goto fail;
    if (ioctlsocket(b, FIONBIO, &mode) == SOCKET_ERROR)
        goto fail;
    pair[0] = a;
    pair[1] = b;
    return 0;
fail:
    if (lst != INVALID_SOCKET)
        closesocket(lst);
    if (a != INVALID_SOCKET)
        closesocket(a);
    if (b != INVALID_SOCKET)
        closesocket(b);
    return -1;
}

static int js_waker_init(JSWaker *w)
{
    SOCKET pair[2];
    if (js_win_loopback_pair(pair))
        return -1;
    w->read_sock = pair[0];
    w->write_sock = pair[1];
    return 0;
}

static void js_waker_signal(JSWaker *w)
{
    /* one byte makes read_sock readable; if the buffer is full a poll
       wakeup is already pending, so WSAEWOULDBLOCK can be ignored */
    send(w->write_sock, "", 1, 0);
}

static void js_waker_clear(JSWaker *w)
{
    char buf[64];
    while (recv(w->read_sock, buf, sizeof(buf), 0) > 0)
        continue;
}

static void js_waker_close(JSWaker *w)
{
    if (w->read_sock != INVALID_SOCKET)
        closesocket(w->read_sock);
    if (w->write_sock != INVALID_SOCKET)
        closesocket(w->write_sock);
    w->read_sock = INVALID_SOCKET;
    w->write_sock = INVALID_SOCKET;
}

#else // !_WIN32

static int js_waker_init(JSWaker *w)
{
    int fds[2];

    if (pipe(fds) < 0)
        return -1;
    fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);
    fcntl(fds[1], F_SETFL, fcntl(fds[1], F_GETFL) | O_NONBLOCK);
    w->read_fd = fds[0];
    w->write_fd = fds[1];
    return 0;
}

static void js_waker_signal(JSWaker *w)
{
    int ret;

    for(;;) {
        ret = write(w->write_fd, "", 1);
        if (ret == 1)
            break;
        /* if errno = EAGAIN the pipe is full and we consider it is
           likely that the poll() will be waked anyway, so we don't
           need to block */
        if (ret < 0 && errno != EINTR)
            break;
    }
}

static void js_waker_clear(JSWaker *w)
{
    uint8_t buf[16];
    int ret;

    for(;;) {
        ret = read(w->read_fd, buf, sizeof(buf));
        if (ret >= 0)
            break;
        if (errno != EINTR)
            break; /* EAGAIN: the pipe is empty, stop instead of spinning */
    }
}

static void js_waker_close(JSWaker *w)
{
    close(w->read_fd);
    close(w->write_fd);
    w->read_fd = -1;
    w->write_fd = -1;
}

#endif // _WIN32

static void js_free_message(JSWorkerMessage *msg);

/* return 1 if a message was handled, 0 if no message */
static int handle_posted_message(JSRuntime *rt, JSContext *ctx,
                                 JSWorkerMessageHandler *port)
{
    JSWorkerMessagePipe *ps = port->recv_pipe;
    int ret;
    struct list_head *el;
    JSWorkerMessage *msg;
    JSValue obj, data_obj, func, retval;

    pthread_mutex_lock(&ps->mutex);
    if (!list_empty(&ps->msg_queue)) {
        el = ps->msg_queue.next;
        msg = list_entry(el, JSWorkerMessage, link);

        /* remove the message from the queue */
        list_del(&msg->link);

        if (list_empty(&ps->msg_queue))
            js_waker_clear(&ps->waker);

        pthread_mutex_unlock(&ps->mutex);

        /* 'func' might be destroyed when calling itself (if it frees the
           handler), so must take extra care */
        func = JS_DupValue(ctx, port->on_message_func);

        data_obj = JS_ReadObject(ctx, msg->data, msg->data_len,
                                 JS_READ_OBJ_SAB | JS_READ_OBJ_REFERENCE);

        js_free_message(msg);

        if (JS_IsException(data_obj))
            goto fail;
        obj = JS_NewObject(ctx);
        if (JS_IsException(obj)) {
            JS_FreeValue(ctx, data_obj);
            goto fail;
        }
        JS_DefinePropertyValueStr(ctx, obj, "data", data_obj, JS_PROP_C_W_E);

        retval = JS_Call(ctx, func, JS_UNDEFINED, 1, (JSValueConst *)&obj);
        JS_FreeValue(ctx, obj);
        if (JS_IsException(retval)) {
        fail:
            js_std_dump_error(ctx);
        } else {
            JS_FreeValue(ctx, retval);
        }
        JS_FreeValue(ctx, func);
        ret = 1;
    } else {
        pthread_mutex_unlock(&ps->mutex);
        ret = 0;
    }
    return ret;
}
#else
static int handle_posted_message(JSRuntime *rt, JSContext *ctx,
                                 JSWorkerMessageHandler *port)
{
    return 0;
}
#endif /* !USE_WORKER */

#if USE_NETWORK
#ifndef _WIN32
/* recv()/recvfrom() waiting for urgent data */
static BOOL js_sock_oob_recv(JSOSSockHandler *sh)
{
    return (sh->magic == MAGIC_SOCKET_RECV || sh->magic == MAGIC_SOCKET_RECVFROM) &&
           (sh->flags & MSG_OOB);
}

/* ms an OOB recv waits before its socket is polled for data again after it
   was woken without urgent data to read */
#define JS_SOCK_OOB_RETRY_MS 20
#endif

/* Dispatch one ready pending socket operation. js_os_poll() calls this when
   the operation's pollfd reports readiness for its magic (or an error flag).
   Shared by POSIX poll() and Win WSAPoll(). */
static void handle_socket_message(JSContext *ctx, JSOSSockHandler *sh)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    intptr_t err = 0;
    intptr_t newfd = -1;
    struct sockaddr_storage sockaddr;
    socklen_t addr_len = sizeof(sockaddr);
    int msg_flags = sh->flags;
    uint8_t *buf = NULL;

    memset(&sockaddr, 0, sizeof(sockaddr));

    /* re-validate the user buffer: it may have been detached or resized
       while the operation was pending. The requested range must still fit,
       otherwise nothing is transferred */
    if (sh->magic != MAGIC_SOCKET_CONNECT && sh->magic != MAGIC_SOCKET_ACCEPT) {
        size_t buflen;
        buf = JS_GetArrayBuffer(ctx, &buflen, sh->bufval);
        if (!buf) {
            JS_FreeValue(ctx, JS_GetException(ctx)); /* clear detached TypeError */
            err = -EINVAL;
            goto done;
        }
        if (sh->offset > buflen || sh->length > buflen - sh->offset) {
            err = -EINVAL;
            goto done;
        }
    }

#if defined(_WIN32)
    /* Non-blocking Winsock sockets reject MSG_WAITALL (WSAEOPNOTSUPP) and cannot
       block anyway; drop it so recv matches POSIX non-blocking semantics. */
    msg_flags &= ~MSG_WAITALL;
#else
#ifdef MSG_NOSIGNAL
    /* never let send() raise SIGPIPE: the failure is reported as -EPIPE */
    if (sh->magic == MAGIC_SOCKET_SEND || sh->magic == MAGIC_SOCKET_SENDTO)
        msg_flags |= MSG_NOSIGNAL;
#endif
#endif

    if (sh->magic == MAGIC_SOCKET_RECV) {
        err = js_get_sockerrno(recv(JS_SOCK(sh->sockfd), (char *)buf + sh->offset,
                                    JS_SOCK_LEN(sh->length), msg_flags));
    } else if (sh->magic == MAGIC_SOCKET_SEND) {
        err = js_get_sockerrno(send(JS_SOCK(sh->sockfd), (char *)buf + sh->offset,
                                    JS_SOCK_LEN(sh->length), msg_flags));
    } else if (sh->magic == MAGIC_SOCKET_RECVFROM) {
        err = js_get_sockerrno(recvfrom(JS_SOCK(sh->sockfd), (char *)buf + sh->offset,
                                        JS_SOCK_LEN(sh->length), msg_flags,
                                        (struct sockaddr *)&sockaddr, &addr_len));
    } else if (sh->magic == MAGIC_SOCKET_SENDTO) {
        addr_len = js_sockaddr_len(&sh->sockaddr);
        err = js_get_sockerrno(sendto(JS_SOCK(sh->sockfd), (char *)buf + sh->offset,
                                      JS_SOCK_LEN(sh->length), msg_flags,
                                      (const struct sockaddr *)&sh->sockaddr, addr_len));
    } else if (sh->magic == MAGIC_SOCKET_CONNECT) {
        /* completion (success or failure) is reported by SO_ERROR on both
           platforms once the socket becomes writable */
        int soerr = 0;
        socklen_t len = sizeof(soerr);
        if (getsockopt(JS_SOCK(sh->sockfd), SOL_SOCKET, SO_ERROR, (char *)&soerr, &len) < 0)
            err = js_get_sockerrno(-1);
        else
            err = soerr ? -soerr : 0;
    } else if (sh->magic == MAGIC_SOCKET_ACCEPT) {
        newfd = accept(JS_SOCK(sh->sockfd), (struct sockaddr *)&sockaddr, &addr_len);
        err = js_get_sockerrno(newfd);
        if (err >= 0) {
            /* the accepted socket must be non-blocking for later async ops */
            int ret = js_sock_setup(newfd);
            if (ret < 0) {
                err = ret;
                js_sock_close(newfd);
                goto done;
            }
            if (js_os_sock_register(rt, newfd) < 0) {
                err = -ENOMEM;
                js_sock_close(newfd);
                goto done;
            }
        }
    }

#ifndef _WIN32
    if (js_sock_oob_recv(sh) && (JS_SOCK_WOULDBLOCK(err) || err == -EINVAL)) {
        /* No urgent data (EINVAL: some stacks report "no out-of-band data"
           that way). Hang-up and error flags and end of stream are
           level-triggered, so they settle the operation like an in-band recv;
           in-band data alone leaves it pending without polling the socket for
           data until the retry delay is over, otherwise it would be
           dispatched again on every poll round. */
        int soerr = 0;
        socklen_t soerr_len = sizeof(soerr);
        char c;
        if (sh->revents & POLLNVAL) {
            err = -EBADF;
        } else if (sh->revents & (POLLERR | POLLHUP)) {
            if (getsockopt(JS_SOCK(sh->sockfd), SOL_SOCKET, SO_ERROR,
                           (char *)&soerr, &soerr_len) != 0)
                soerr = 0;
            err = soerr ? -(intptr_t)soerr : 0;
        } else if (recv(JS_SOCK(sh->sockfd), &c, 1, MSG_PEEK) == 0) {
            err = 0; /* end of stream */
        } else {
            sh->oob_retry = get_time_ms() + JS_SOCK_OOB_RETRY_MS;
            return;
        }
    }
#endif
    /* spurious readiness: keep the operation pending for the next poll */
    if (JS_SOCK_WOULDBLOCK(err))
        return;

done:
    {
        JSValue promiseval;
        if (err < 0) {
            promiseval = JS_NewInt32(ctx, (int)err);
        } else if (sh->magic == MAGIC_SOCKET_ACCEPT || sh->magic == MAGIC_SOCKET_RECVFROM) {
            JSValue addrObj = JS_ToSockaddrObj(ctx, &sockaddr);
            promiseval = JS_NewArray(ctx);
            if (JS_IsException(promiseval) || JS_IsException(addrObj)) {
                JS_FreeValue(ctx, promiseval);
                JS_FreeValue(ctx, addrObj);
                JS_FreeValue(ctx, JS_GetException(ctx));
                if (sh->magic == MAGIC_SOCKET_ACCEPT) {
                    /* the new handle never reaches JS: release it */
                    js_os_sock_unregister(rt, err);
                    js_sock_close(err);
                }
                promiseval = JS_NewInt32(ctx, -ENOMEM);
                err = -ENOMEM;
            } else {
                /* accept: err is the new handle; recvfrom: err is the count */
                JS_DefinePropertyValueUint32(ctx, promiseval, 0, JS_NewInt64(ctx, err), JS_PROP_C_W_E);
                JS_DefinePropertyValueUint32(ctx, promiseval, 1, addrObj, JS_PROP_C_W_E);
            }
        } else {
            promiseval = JS_NewInt64(ctx, err);
        }
        js_call_settle(ctx, err < 0 ? sh->reject : sh->resolve, promiseval);
        JS_FreeValue(ctx, promiseval);
        free_sock_handler(rt, sh);
    }
}
#endif /* USE_NETWORK */

/* unified dynamic pollfd array helpers shared by POSIX poll / Win WSAPoll */
static no_inline int js_poll_expand(JSThreadState *ts)
{
    js_pollfd *new_fds;
    int new_size = max_int(ts->poll_fds_size +
                           ts->poll_fds_size / 2, 16);
    new_fds = realloc(ts->poll_fds, new_size * sizeof(js_pollfd));
    if (!new_fds)
        return -1;
    ts->poll_fds = new_fds;
    ts->poll_fds_size = new_size;
    return 0;
}

/* Add fd to the poll array, or reuse an existing entry for the same fd
   (OR-ing the events). Returns the entry index, or -1 on error. Keeping fds
   unique matters because macOS poll() reports revents on only one of several
   duplicate-fd entries, which would otherwise dispatch handlers out of order.
   The lookup is a linear scan, so building the poll set is O(n^2) in the
   number of pending operations; large-scale concurrency is not a target yet. */
static int js_poll_add_poll_fd(JSThreadState *ts, int *pnfds, intptr_t fd, int events)
{
    js_pollfd *fds;
    int i, nfds = *pnfds;
    for (i = 0; i < nfds; i++) {
        if (ts->poll_fds[i].fd == JS_SOCK(fd)) {
            ts->poll_fds[i].events |= events;
            return i;
        }
    }
    if (unlikely(nfds >= ts->poll_fds_size)) {
        if (js_poll_expand(ts))
            return -1;
    }
    fds = &ts->poll_fds[nfds++];
    fds->fd = JS_SOCK(fd);
    fds->events = events;
    fds->revents = 0;
    *pnfds = nfds;
    return nfds - 1;
}

#if USE_NETWORK
/* readiness mask for a pending socket operation; CONNECT watches both
   directions and resolves via SO_ERROR, errors arrive as POLLERR/HUP.
   OOB data is reported as POLLPRI, not POLLIN; WSAPoll has no POLLPRI
   (the whole call fails with WSAEINVAL), so on Windows OOB recvs are
   refused up front (see js_os_recv_send) and plain POLLIN is enough. */
static int js_sock_poll_events(JSOSSockHandler *sh)
{
    switch (sh->magic) {
    case MAGIC_SOCKET_SEND:
    case MAGIC_SOCKET_SENDTO:
        return POLLOUT;
    case MAGIC_SOCKET_CONNECT:
        return POLLIN | POLLOUT;
    default: /* RECV / RECVFROM / ACCEPT */
#if defined(_WIN32)
        return POLLIN;
#else
        if (!js_sock_oob_recv(sh))
            return POLLIN;
        /* In-band data and end of stream are reported as POLLIN although an
           OOB recv cannot read them. Once woken that way the operation is not
           polled for data until its retry delay is over (see
           handle_socket_message), so the wake-up does not repeat on every
           poll round; errors and hang-ups are always reported. */
        return (sh->oob_retry > get_time_ms()) ? 0 : (POLLIN | POLLPRI);
#endif
    }
}

/* pending socket operations and DNS requests keep the event loop alive */
static BOOL js_net_pending(JSThreadState *ts)
{
    return !list_empty(&ts->os_sock_handlers) || ts->resolver.outstanding != 0;
}

#ifndef _WIN32
/* time in ms (>= 0, -1 if none) until a pending operation has to be polled
   again: an OOB recv waiting out its retry delay gets data readiness back
   when it ends */
static int64_t js_net_poll_delay(JSThreadState *ts)
{
    int64_t delay = -1, now;
    struct list_head *el;
    if (list_empty(&ts->os_sock_handlers))
        return -1;
    now = get_time_ms();
    list_for_each(el, &ts->os_sock_handlers) {
        JSOSSockHandler *sh = list_entry(el, JSOSSockHandler, link);
        if (js_sock_oob_recv(sh) && sh->oob_retry > now &&
            (delay < 0 || sh->oob_retry - now < delay))
            delay = sh->oob_retry - now;
    }
    return delay;
}
#endif

/* add the pending socket operations and the resolver waker to the poll set.
   Returns -1 on memory shortage */
static int js_net_add_poll_fds(JSThreadState *ts, int *pnfds, int *presolver_fd_index)
{
    struct list_head *el;
    *presolver_fd_index = -1;
    list_for_each(el, &ts->os_sock_handlers) {
        JSOSSockHandler *sh = list_entry(el, JSOSSockHandler, link);
        sh->poll_fd_index = js_poll_add_poll_fd(ts, pnfds, sh->sockfd, js_sock_poll_events(sh));
        if (sh->poll_fd_index < 0)
            return -1;
    }
    if (ts->resolver.started) {
        *presolver_fd_index = js_poll_add_poll_fd(ts, pnfds, JS_WAKER_READ_FD(ts->resolver.waker), POLLIN);
        if (*presolver_fd_index < 0)
            return -1;
    }
    return 0;
}

/* dispatch one ready pending socket operation. Returns TRUE if it did: the
   handler list may have been modified meanwhile */
static BOOL js_net_poll_dispatch(JSContext *ctx, JSThreadState *ts)
{
    struct list_head *el;
    list_for_each(el, &ts->os_sock_handlers) {
        JSOSSockHandler *sh = list_entry(el, JSOSSockHandler, link);
        int re = ts->poll_fds[sh->poll_fd_index].revents;
        if (re & (js_sock_poll_events(sh) | POLLERR | POLLHUP | POLLNVAL)) {
            sh->revents = re;
            handle_socket_message(ctx, sh);
            return TRUE;
        }
    }
    return FALSE;
}

/* drain the completed DNS requests when the resolver waker is readable.
   Returns TRUE if the waker was readable */
static BOOL js_net_poll_drain(JSContext *ctx, JSThreadState *ts, int resolver_fd_index)
{
    if (resolver_fd_index >= 0 && ts->poll_fds[resolver_fd_index].revents != 0) {
        js_waker_clear(&ts->resolver.waker);
        js_resolver_drain(ctx);
        return TRUE;
    }
    return FALSE;
}
#else
#define js_net_pending(ts) 0
#endif /* USE_NETWORK */

#if defined(_WIN32)
/* stdin cannot be waited on by WSAPoll. A helper thread does blocking
   ReadFile into a mutex-protected buffer and signals a waker; the main loop
   waits on that waker and os.read(0) drains the buffer. */
typedef struct JSStdinState {
    HANDLE thread;
    HANDLE hStdin;
    BOOL is_console;
    CRITICAL_SECTION mutex;
    uint8_t *buf;
    size_t buf_len;
    size_t buf_cap;
    BOOL eof;
    volatile LONG stop;
    JSWaker waker;
} JSStdinState;

static DWORD WINAPI js_stdin_thread(LPVOID arg)
{
    JSStdinState *s = arg;
    uint8_t tmp[4096];
    while (!InterlockedCompareExchange(&s->stop, 0, 0)) {
        DWORD n = 0;
        /* a console input handle is waitable: poll with a timeout so stop is
           honored promptly without relying on I/O cancellation */
        if (s->is_console &&
            WaitForSingleObject(s->hStdin, 50) == WAIT_TIMEOUT)
            continue;
        if (!ReadFile(s->hStdin, tmp, sizeof(tmp), &n, NULL) || n == 0) {
            EnterCriticalSection(&s->mutex);
            s->eof = TRUE;
            LeaveCriticalSection(&s->mutex);
            js_waker_signal(&s->waker);
            break;
        }
        EnterCriticalSection(&s->mutex);
        if (s->buf_len + n > s->buf_cap) {
            size_t new_cap = s->buf_cap ? s->buf_cap * 2 : 4096;
            uint8_t *new_buf;
            if (new_cap < s->buf_len + n)
                new_cap = s->buf_len + n;
            new_buf = realloc(s->buf, new_cap);
            if (!new_buf) {
                /* out of memory: report EOF rather than drop the input */
                s->eof = TRUE;
                LeaveCriticalSection(&s->mutex);
                js_waker_signal(&s->waker);
                break;
            }
            s->buf = new_buf;
            s->buf_cap = new_cap;
        }
        memcpy(s->buf + s->buf_len, tmp, n);
        s->buf_len += n;
        LeaveCriticalSection(&s->mutex);
        js_waker_signal(&s->waker);
    }
    return 0;
}

static int js_stdin_start(JSThreadState *ts)
{
    JSStdinState *s;
    if (ts->stdin_state)
        return 0;
    s = malloc(sizeof(*s));
    if (!s)
        return -1;
    memset(s, 0, sizeof(*s));
    s->hStdin = GetStdHandle(STD_INPUT_HANDLE);
    s->is_console = (GetFileType(s->hStdin) == FILE_TYPE_CHAR);
    InitializeCriticalSection(&s->mutex);
    if (js_waker_init(&s->waker))
        goto fail;
    s->thread = CreateThread(NULL, 0, js_stdin_thread, s, 0, NULL);
    if (!s->thread)
        goto fail_waker;
    ts->stdin_state = s;
    return 0;
fail_waker:
    js_waker_close(&s->waker);
fail:
    DeleteCriticalSection(&s->mutex);
    free(s);
    return -1;
}

static ssize_t js_stdin_read(JSThreadState *ts, uint8_t *buf, size_t len)
{
    JSStdinState *s = ts->stdin_state;
    size_t n;
    BOOL eof;
    if (!s)
        return -JS_EAGAIN;
    EnterCriticalSection(&s->mutex);
    n = len < s->buf_len ? len : s->buf_len;
    if (n > 0) {
        memcpy(buf, s->buf, n);
        memmove(s->buf, s->buf + n, s->buf_len - n);
        s->buf_len -= n;
    }
    eof = s->eof;
    /* the waker is readable while input is buffered or at EOF, like a
       level-triggered poll() on a pipe: the signal is consumed only once the
       buffer is drained. This runs under the mutex, after the reader thread
       has appended, so a concurrent signal is never lost */
    if (s->buf_len == 0 && !eof)
        js_waker_clear(&s->waker);
    LeaveCriticalSection(&s->mutex);
    if (n > 0)
        return (ssize_t)n;
    return eof ? 0 : -JS_EAGAIN;
}

static void js_stdin_stop(JSThreadState *ts)
{
    JSStdinState *s = ts->stdin_state;
    if (!s)
        return;
    ts->stdin_state = NULL;
    InterlockedExchange(&s->stop, 1);
    /* the console ReadFile is synchronous: CancelSynchronousIo targets the
       thread; CancelIoEx covers redirected pipe/disk handles */
    CancelSynchronousIo(s->thread);
    CancelIoEx(s->hStdin, NULL);
    if (WaitForSingleObject(s->thread, 250) == WAIT_OBJECT_0) {
        CloseHandle(s->thread);
        js_waker_close(&s->waker);
        DeleteCriticalSection(&s->mutex);
        free(s->buf);
        free(s);
    } else {
        /* a console line-input ReadFile may ignore cancellation mid-line:
           orphan the state (keep it allocated) so the still-running thread
           never touches freed memory; it exits on input or at process end */
        CloseHandle(s->thread);
    }
}
#endif /* _WIN32 */

#if defined(_WIN32)

/* Windows event loop, driven by WSAPoll: every descriptor (sockets, the
   socket based wakers, worker ports, the resolver and stdin waker) is a
   pollfd. WaitForMultipleObjects cannot wait on sockets (and is limited to
   64 kernel handles), so Winsock backs the loop even with USE_NETWORK=0 and
   ws2_32 is linked unconditionally. */
static int js_os_poll(JSContext *ctx)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    int min_delay, nfds, atomics_fd_index, stdin_fd_index;
#if USE_NETWORK
    int resolver_fd_index;
#endif
    int64_t cur_time, delay;
    struct list_head *el;

    /* dispatch pending signals in the main thread */
    if (!ts->recv_pipe && unlikely(os_pending_signals != 0)) {
        JSOSSignalHandler *sh;
        uint64_t mask;
        list_for_each(el, &ts->os_signal_handlers) {
            sh = list_entry(el, JSOSSignalHandler, link);
            mask = (uint64_t)1 << sh->sig_num;
            if (os_pending_signals & mask) {
                os_pending_signals &= ~mask;
                call_handler(ctx, sh->func);
                return 0;
            }
        }
    }

    delay = JS_AtomicsPollWaiters(ctx);

    if (list_empty(&ts->os_rw_handlers) && !js_net_pending(ts) &&
        list_empty(&ts->os_timers) && list_empty(&ts->port_list) && delay < 0)
        return -1; /* no more events */

    min_delay = 10000;
    if (delay >= 0 && delay < min_delay)
        min_delay = delay;

    if (!list_empty(&ts->os_timers)) {
        cur_time = get_time_ms();
        list_for_each(el, &ts->os_timers) {
            JSOSTimer *th = list_entry(el, JSOSTimer, link);
            delay = th->timeout - cur_time;
            if (delay <= 0) {
                JSValue func = th->func;
                th->func = JS_UNDEFINED;
                free_timer(rt, th);
                call_handler(ctx, func);
                JS_FreeValue(ctx, func);
                return 0;
            } else if (delay < min_delay) {
                min_delay = delay;
            }
        }
    }

    nfds = 0;
#if USE_NETWORK
    if (js_net_add_poll_fds(ts, &nfds, &resolver_fd_index))
        return -1;
#endif

    list_for_each(el, &ts->port_list) {
        JSWorkerMessageHandler *port = list_entry(el, JSWorkerMessageHandler, link);
        if (!JS_IsNull(port->on_message_func)) {
            port->poll_fd_index = js_poll_add_poll_fd(ts, &nfds, JS_WAKER_READ_FD(port->recv_pipe->waker), POLLIN);
            if (port->poll_fd_index < 0)
                return -1;
        }
    }

    stdin_fd_index = -1;
    if (ts->stdin_state) {
        JSOSRWHandler *rh;
        list_for_each(el, &ts->os_rw_handlers) {
            rh = list_entry(el, JSOSRWHandler, link);
            if (rh->fd == 0 && !JS_IsNull(rh->rw_func[0])) {
                stdin_fd_index = js_poll_add_poll_fd(ts, &nfds, JS_WAKER_READ_FD(ts->stdin_state->waker), POLLIN);
                if (stdin_fd_index < 0)
                    return -1;
                break;
            }
        }
    }

    atomics_fd_index = js_poll_add_poll_fd(ts, &nfds, JS_WAKER_READ_FD(ts->atomics_async_waker), POLLIN);
    if (atomics_fd_index < 0)
        return -1;

    nfds = WSAPoll(ts->poll_fds, nfds, min_delay);
    if (nfds == SOCKET_ERROR) {
        /* a stale handle makes the whole call fail (WSAENOTSOCK...): report
           once, back off briefly and retry; the set is rebuilt every round.
           Not expected to happen: every handle in the set is registered */
        static BOOL poll_error_reported;
        if (!poll_error_reported) {
            poll_error_reported = TRUE;
            fprintf(stderr, "WSAPoll failed with error %d\n",
                    WSAGetLastError());
        }
        Sleep(10);
        goto done;
    }
    if (nfds > 0) {
#if USE_NETWORK
        if (js_net_poll_dispatch(ctx, ts))
            goto done;
#endif

        list_for_each(el, &ts->port_list) {
            JSWorkerMessageHandler *port = list_entry(el, JSWorkerMessageHandler, link);
            if (!JS_IsNull(port->on_message_func) &&
                ts->poll_fds[port->poll_fd_index].revents != 0) {
                if (handle_posted_message(rt, ctx, port))
                    goto done;
            }
        }

        if (stdin_fd_index >= 0 && ts->poll_fds[stdin_fd_index].revents != 0) {
            JSOSRWHandler *rh;
            list_for_each(el, &ts->os_rw_handlers) {
                rh = list_entry(el, JSOSRWHandler, link);
                if (rh->fd == 0 && !JS_IsNull(rh->rw_func[0])) {
                    call_handler(ctx, rh->rw_func[0]);
                    goto done;
                }
            }
        }

#if USE_NETWORK
        if (js_net_poll_drain(ctx, ts, resolver_fd_index))
            goto done;
#endif

        if (ts->poll_fds[atomics_fd_index].revents != 0)
            js_waker_clear(&ts->atomics_async_waker);
    }
 done:
    return 0;
}

#else

static int js_os_poll(JSContext *ctx)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    int min_delay, nfds, atomics_fd_index;
#if USE_NETWORK
    int resolver_fd_index;
#endif
    int64_t cur_time, delay;
    JSOSRWHandler *rh;
    struct list_head *el;

    /* only check signals in the main thread */
    if (!ts->recv_pipe &&
        unlikely(os_pending_signals != 0)) {
        JSOSSignalHandler *sh;
        uint64_t mask;

        list_for_each(el, &ts->os_signal_handlers) {
            sh = list_entry(el, JSOSSignalHandler, link);
            mask = (uint64_t)1 << sh->sig_num;
            if (os_pending_signals & mask) {
                os_pending_signals &= ~mask;
                call_handler(ctx, sh->func);
                return 0;
            }
        }
    }

    delay = JS_AtomicsPollWaiters(ctx);

    if (list_empty(&ts->os_rw_handlers) && !js_net_pending(ts) &&
        list_empty(&ts->os_timers) && list_empty(&ts->port_list) && delay < 0)
        return -1; /* no more events */

    min_delay = 10000;
    if (delay >= 0 && delay < min_delay)
        min_delay = delay;

    if (!list_empty(&ts->os_timers)) {
        cur_time = get_time_ms();
        list_for_each(el, &ts->os_timers) {
            JSOSTimer *th = list_entry(el, JSOSTimer, link);
            delay = th->timeout - cur_time;
            if (delay <= 0) {
                JSValue func;
                /* the timer expired */
                func = th->func;
                th->func = JS_UNDEFINED;
                free_timer(rt, th);
                call_handler(ctx, func);
                JS_FreeValue(ctx, func);
                return 0;
            } else if (delay < min_delay) {
                min_delay = delay;
            }
        }
    }

#if USE_NETWORK
    /* wake up when the retry delay of an OOB recv ends */
    delay = js_net_poll_delay(ts);
    if (delay >= 0 && delay < min_delay)
        min_delay = delay;
#endif

    nfds = 0;
    list_for_each(el, &ts->os_rw_handlers) {
        int events;

        rh = list_entry(el, JSOSRWHandler, link);
        events = 0;
        if (!JS_IsNull(rh->rw_func[0]))
            events |= POLLIN;
        if (!JS_IsNull(rh->rw_func[1]))
            events |= POLLOUT;
        if (events) {
            rh->poll_fd_index = js_poll_add_poll_fd(ts, &nfds, rh->fd, events);
            if (rh->poll_fd_index < 0)
                return -1;
        }
    }

#if USE_NETWORK
    if (js_net_add_poll_fds(ts, &nfds, &resolver_fd_index))
        return -1;
#endif

    list_for_each(el, &ts->port_list) {
        JSWorkerMessageHandler *port = list_entry(el, JSWorkerMessageHandler, link);
        if (!JS_IsNull(port->on_message_func)) {
            port->poll_fd_index = js_poll_add_poll_fd(ts, &nfds, JS_WAKER_READ_FD(port->recv_pipe->waker), POLLIN);
            if (port->poll_fd_index < 0)
                return -1;
        }
    }

    atomics_fd_index = js_poll_add_poll_fd(ts, &nfds, JS_WAKER_READ_FD(ts->atomics_async_waker), POLLIN);
    if (atomics_fd_index < 0)
        return -1;

    nfds = poll(ts->poll_fds, nfds, min_delay);
    if (nfds > 0) {
        list_for_each(el, &ts->os_rw_handlers) {
            rh = list_entry(el, JSOSRWHandler, link);
            if (!JS_IsNull(rh->rw_func[0]) &&
                (ts->poll_fds[rh->poll_fd_index].revents & (POLLERR | POLLHUP | POLLNVAL | POLLIN))) {
                call_handler(ctx, rh->rw_func[0]);
                /* must stop because the list may have been modified */
                goto done;
            }
            if (!JS_IsNull(rh->rw_func[1]) &&
                (ts->poll_fds[rh->poll_fd_index].revents & (POLLERR | POLLHUP | POLLNVAL | POLLOUT))) {
                call_handler(ctx, rh->rw_func[1]);
                /* must stop because the list may have been modified */
                goto done;
            }
        }

#if USE_NETWORK
        if (js_net_poll_dispatch(ctx, ts))
            goto done;
#endif

        list_for_each(el, &ts->port_list) {
            JSWorkerMessageHandler *port = list_entry(el, JSWorkerMessageHandler, link);
            if (!JS_IsNull(port->on_message_func)) {
                if (ts->poll_fds[port->poll_fd_index].revents != 0) {
                    if (handle_posted_message(rt, ctx, port))
                        goto done;
                }
            }
        }

#if USE_NETWORK
        if (js_net_poll_drain(ctx, ts, resolver_fd_index))
            goto done;
#endif

        if (ts->poll_fds[atomics_fd_index].revents != 0) {
            js_waker_clear(&ts->atomics_async_waker);
        }
    }
 done:
    return 0;
}
#endif /* !_WIN32 */

#if USE_NETWORK
/* Build a SocketAddrInfo[] JS array from a getaddrinfo result chain.
   Shared by the synchronous getaddrinfo and the async resolver drain.
   canonname is exposed only when the caller's ai_flags request AI_CANONNAME. */
static JSValue js_build_addrinfo_array(JSContext *ctx, struct addrinfo *ai,
                                       int ai_flags)
{
    JSValue arr = JS_NewArray(ctx);
    struct addrinfo *it;
    uint32_t idx = 0;
    if (JS_IsException(arr))
        return arr;
    for (it = ai; it; it = it->ai_next) {
        JSValue obj = JS_NewObject(ctx);
        struct sockaddr_storage ss;
        struct sockaddr_in *s4 = (struct sockaddr_in *)&ss;
        struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)&ss;
        char ip_str[INET6_ADDRSTRLEN];
        const char *ip_ptr;
        const void *sin_addr;
        uint16_t sin_port;
        socklen_t ip_len;
        if (JS_IsException(obj)) {
            JS_FreeValue(ctx, arr);
            return JS_EXCEPTION;
        }
        JS_DefinePropertyValueStr(ctx, obj, "flags", JS_NewInt32(ctx, it->ai_flags), JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, obj, "family", JS_NewInt32(ctx, it->ai_family), JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, obj, "socktype", JS_NewInt32(ctx, it->ai_socktype), JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, obj, "protocol", JS_NewInt32(ctx, it->ai_protocol), JS_PROP_C_W_E);
        memset(&ss, 0, sizeof(ss));
        if (it->ai_addr && it->ai_addrlen <= sizeof(ss))
            memcpy(&ss, it->ai_addr, it->ai_addrlen);
        /* flatten addr/port so the entry can be passed to bind()/connect() */
        if (ss.ss_family == AF_INET) {
            sin_addr = &s4->sin_addr; sin_port = s4->sin_port; ip_len = INET_ADDRSTRLEN;
        } else if (ss.ss_family == AF_INET6) {
            sin_addr = &s6->sin6_addr; sin_port = s6->sin6_port; ip_len = INET6_ADDRSTRLEN;
        } else {
            sin_addr = NULL; sin_port = 0; ip_len = 0;
        }
        ip_ptr = sin_addr ? inet_ntop(ss.ss_family, sin_addr, ip_str, ip_len) : NULL;
        JS_DefinePropertyValueStr(ctx, obj, "addr",
            ip_ptr ? JS_NewString(ctx, ip_ptr) : JS_NULL, JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, obj, "port", JS_NewUint32(ctx, ntohs(sin_port)), JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, obj, "canonname",
            (ai_flags & AI_CANONNAME) && it->ai_canonname ? JS_NewString(ctx, it->ai_canonname) : JS_NULL,
            JS_PROP_C_W_E);
        JS_DefinePropertyValueUint32(ctx, arr, idx++, obj, JS_PROP_C_W_E);
    }
    return arr;
}

/* free a resolver request's C data and JS references */
static void js_resolver_request_free(JSRuntime *rt, JSResolverRequest *req)
{
    if (req->ai)
        freeaddrinfo(req->ai);
    free(req->node);
    free(req->service);
    free(req->host);
    free(req->serv);
    JS_FreeValueRT(rt, req->resolve);
    JS_FreeValueRT(rt, req->reject);
    js_free_rt(rt, req);
}

/* resolver thread: blocking DNS off the main loop. Only C data is touched
   here; resolve/reject are never accessed from this thread. */
static void *js_resolver_thread(void *arg)
{
    JSResolver *r = arg;
    for (;;) {
        JSResolverRequest *req;
        struct list_head *el;

        pthread_mutex_lock(&r->mutex);
        while (!atomic_load(&r->stop) && list_empty(&r->pending))
            pthread_cond_wait(&r->cond, &r->mutex);
        if (atomic_load(&r->stop)) {
            pthread_mutex_unlock(&r->mutex);
            break;
        }
        el = r->pending.next;
        list_del(el);
        req = list_entry(el, JSResolverRequest, link);
        pthread_mutex_unlock(&r->mutex);

        if (req->type == 0) {
            struct addrinfo *ai = NULL;
            int ret = getaddrinfo(req->node, req->service, &req->hints, &ai);
            req->ai = ai;
            req->err = ret ? js_eai_norm(ret) : 0;
        } else {
            char host[NI_MAXHOST], serv[NI_MAXSERV];
            socklen_t len = js_sockaddr_len(&req->sockaddr);
            int ret = getnameinfo((struct sockaddr *)&req->sockaddr, len,
                                  host, sizeof(host), serv, sizeof(serv), req->ni_flags);
            if (ret == 0) {
                req->host = strdup(host);
                req->serv = strdup(serv);
                req->err = (req->host && req->serv) ? 0 : -ENOMEM;
            } else {
                req->err = js_eai_norm(ret);
            }
        }

        pthread_mutex_lock(&r->mutex);
        list_add_tail(&req->link, &r->done);
        pthread_mutex_unlock(&r->mutex);
        js_waker_signal(&r->waker);
    }
    return NULL;
}

/* create the resolver resources on first use: mutex, cond, waker and thread.
   Returns 0 on success, -1 on error */
static int js_resolver_start(JSRuntime *rt)
{
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    JSResolver *r = &ts->resolver;

    if (r->started)
        return 0;
    atomic_init(&r->stop, 0);
    if (pthread_mutex_init(&r->mutex, NULL))
        return -1;
    if (pthread_cond_init(&r->cond, NULL)) {
        pthread_mutex_destroy(&r->mutex);
        return -1;
    }
    if (js_waker_init(&r->waker)) {
        pthread_cond_destroy(&r->cond);
        pthread_mutex_destroy(&r->mutex);
        return -1;
    }
    if (pthread_create(&r->thread, NULL, js_resolver_thread, r)) {
        js_waker_close(&r->waker);
        pthread_cond_destroy(&r->cond);
        pthread_mutex_destroy(&r->mutex);
        return -1;
    }
    r->started = TRUE;
    return 0;
}

/* hand a fully-populated C request to the resolver and return its promise */
static JSValue js_resolver_submit(JSContext *ctx, JSResolverRequest *req)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    JSResolver *r = &ts->resolver;
    JSValue promise, resolving_funcs[2];

    promise = JS_NewPromiseCapability(ctx, resolving_funcs);
    if (JS_IsException(promise))
        return JS_EXCEPTION;
    req->resolve = JS_DupValue(ctx, resolving_funcs[0]);
    req->reject = JS_DupValue(ctx, resolving_funcs[1]);
    JS_FreeValue(ctx, resolving_funcs[0]);
    JS_FreeValue(ctx, resolving_funcs[1]);

    if (js_resolver_start(rt)) {
        JS_FreeValue(ctx, promise);
        JS_ThrowInternalError(ctx, "unable to start DNS resolver");
        return JS_EXCEPTION;
    }
    pthread_mutex_lock(&r->mutex);
    list_add_tail(&req->link, &r->pending);
    r->outstanding++;
    pthread_cond_signal(&r->cond);
    pthread_mutex_unlock(&r->mutex);
    return promise;
}

/* main-thread drain of completed requests: build JS results and settle the
   promises. Called from js_os_poll() when the resolver waker is readable. */
static void js_resolver_drain(JSContext *ctx)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    JSResolver *r = &ts->resolver;

    for (;;) {
        JSResolverRequest *req;
        struct list_head *el;
        JSValue result;

        pthread_mutex_lock(&r->mutex);
        if (list_empty(&r->done)) {
            pthread_mutex_unlock(&r->mutex);
            break;
        }
        el = r->done.next;
        list_del(el);
        req = list_entry(el, JSResolverRequest, link);
        pthread_mutex_unlock(&r->mutex);

        if (req->err != 0) {
            result = JS_NewInt32(ctx, req->err);
        } else if (req->type == 0) {
            result = js_build_addrinfo_array(ctx, req->ai, req->hints.ai_flags);
            if (JS_IsException(result)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
                result = JS_NewInt32(ctx, -ENOMEM);
                req->err = -ENOMEM;
            }
        } else {
            result = JS_NewObject(ctx);
            if (JS_IsException(result)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
                result = JS_NewInt32(ctx, -ENOMEM);
                req->err = -ENOMEM;
            } else {
                JS_DefinePropertyValueStr(ctx, result, "host",
                    JS_NewString(ctx, req->host ? req->host : ""), JS_PROP_C_W_E);
                JS_DefinePropertyValueStr(ctx, result, "service",
                    JS_NewString(ctx, req->serv ? req->serv : ""), JS_PROP_C_W_E);
            }
        }
        js_call_settle(ctx, req->err != 0 ? req->reject : req->resolve, result);
        JS_FreeValue(ctx, result);
        js_resolver_request_free(rt, req);
        r->outstanding--;
    }
}

/* stop the resolver thread and free any leftover requests (free_handlers).
   A lookup in flight keeps pthread_join waiting until the blocking
   getaddrinfo/getnameinfo returns (bounded by its timeout). The CLI is
   unaffected: the loop only exits with resolver.outstanding == 0 and
   std.exit() never reaches here; embedded hosts destroying a runtime
   mid-lookup pay that bounded wait (orphaning the thread instead would
   leak the waker/mutex/cond and the JSResolver, which lives inside
   JSThreadState). */
static void js_resolver_stop(JSRuntime *rt)
{
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    JSResolver *r = &ts->resolver;
    struct list_head *el, *el1;

    if (r->started) {
        if (r->outstanding != 0)
            fprintf(stderr, "resolver stop: waiting for %d in-flight DNS "
                    "request(s)\n", r->outstanding);
        atomic_store(&r->stop, 1);
        pthread_mutex_lock(&r->mutex);
        pthread_cond_broadcast(&r->cond);
        pthread_mutex_unlock(&r->mutex);
        pthread_join(r->thread, NULL);
        r->started = FALSE;
        js_waker_close(&r->waker);
        pthread_mutex_destroy(&r->mutex);
        pthread_cond_destroy(&r->cond);
    }
    list_for_each_safe(el, el1, &r->pending) {
        JSResolverRequest *req = list_entry(el, JSResolverRequest, link);
        list_del(el);
        js_resolver_request_free(rt, req);
    }
    list_for_each_safe(el, el1, &r->done) {
        JSResolverRequest *req = list_entry(el, JSResolverRequest, link);
        list_del(el);
        js_resolver_request_free(rt, req);
    }
}
#endif /* USE_NETWORK */

static JSValue make_obj_error(JSContext *ctx,
                              JSValue obj,
                              int err)
{
    JSValue arr;
    if (JS_IsException(obj))
        return obj;
    arr = JS_NewArray(ctx);
    if (JS_IsException(arr))
        return JS_EXCEPTION;
    JS_DefinePropertyValueUint32(ctx, arr, 0, obj,
                                 JS_PROP_C_W_E);
    JS_DefinePropertyValueUint32(ctx, arr, 1, JS_NewInt32(ctx, err),
                                 JS_PROP_C_W_E);
    return arr;
}

static JSValue make_string_error(JSContext *ctx,
                                 const char *buf,
                                 int err)
{
    return make_obj_error(ctx, JS_NewString(ctx, buf), err);
}

/* return [cwd, errorcode] */
static JSValue js_os_getcwd(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    char buf[PATH_MAX];
    int err;

    if (!getcwd(buf, sizeof(buf))) {
        buf[0] = '\0';
        err = errno;
    } else {
        err = 0;
    }
    return make_string_error(ctx, buf, err);
}

static JSValue js_os_chdir(JSContext *ctx, JSValueConst this_val,
                           int argc, JSValueConst *argv)
{
    const char *target;
    int err;

    target = JS_ToCString(ctx, argv[0]);
    if (!target)
        return JS_EXCEPTION;
    err = js_get_errno(chdir(target));
    JS_FreeCString(ctx, target);
    return JS_NewInt32(ctx, err);
}

static JSValue js_os_mkdir(JSContext *ctx, JSValueConst this_val,
                           int argc, JSValueConst *argv)
{
    int mode, ret;
    const char *path;

    if (argc >= 2) {
        if (JS_ToInt32(ctx, &mode, argv[1]))
            return JS_EXCEPTION;
    } else {
        mode = 0777;
    }
    path = JS_ToCString(ctx, argv[0]);
    if (!path)
        return JS_EXCEPTION;
#if defined(_WIN32)
    (void)mode;
    ret = js_get_errno(mkdir(path));
#else
    ret = js_get_errno(mkdir(path, mode));
#endif
    JS_FreeCString(ctx, path);
    return JS_NewInt32(ctx, ret);
}

/* return [array, errorcode] */
static JSValue js_os_readdir(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    const char *path;
    DIR *f;
    struct dirent *d;
    JSValue obj;
    int err;
    uint32_t len;

    path = JS_ToCString(ctx, argv[0]);
    if (!path)
        return JS_EXCEPTION;
    obj = JS_NewArray(ctx);
    if (JS_IsException(obj)) {
        JS_FreeCString(ctx, path);
        return JS_EXCEPTION;
    }
    f = opendir(path);
    if (!f)
        err = errno;
    else
        err = 0;
    JS_FreeCString(ctx, path);
    if (!f)
        goto done;
    len = 0;
    for(;;) {
        errno = 0;
        d = readdir(f);
        if (!d) {
            err = errno;
            break;
        }
        JS_DefinePropertyValueUint32(ctx, obj, len++,
                                     JS_NewString(ctx, d->d_name),
                                     JS_PROP_C_W_E);
    }
    closedir(f);
 done:
    return make_obj_error(ctx, obj, err);
}

#if !defined(_WIN32)
static int64_t timespec_to_ms(const struct timespec *tv)
{
    return (int64_t)tv->tv_sec * 1000 + (tv->tv_nsec / 1000000);
}
#endif

/* return [obj, errcode] */
static JSValue js_os_stat(JSContext *ctx, JSValueConst this_val,
                          int argc, JSValueConst *argv, int is_lstat)
{
    const char *path;
    int err, res;
    struct stat st;
    JSValue obj;

    path = JS_ToCString(ctx, argv[0]);
    if (!path)
        return JS_EXCEPTION;
#if defined(_WIN32)
    res = stat(path, &st);
#else
    if (is_lstat)
        res = lstat(path, &st);
    else
        res = stat(path, &st);
#endif
    if (res < 0)
        err = errno;
    else
        err = 0;
    JS_FreeCString(ctx, path);
    if (res < 0) {
        obj = JS_NULL;
    } else {
        obj = JS_NewObject(ctx);
        if (JS_IsException(obj))
            return JS_EXCEPTION;
        JS_DefinePropertyValueStr(ctx, obj, "dev",
                                  JS_NewInt64(ctx, st.st_dev),
                                  JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, obj, "ino",
                                  JS_NewInt64(ctx, st.st_ino),
                                  JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, obj, "mode",
                                  JS_NewInt32(ctx, st.st_mode),
                                  JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, obj, "nlink",
                                  JS_NewInt64(ctx, st.st_nlink),
                                  JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, obj, "uid",
                                  JS_NewInt64(ctx, st.st_uid),
                                  JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, obj, "gid",
                                  JS_NewInt64(ctx, st.st_gid),
                                  JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, obj, "rdev",
                                  JS_NewInt64(ctx, st.st_rdev),
                                  JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, obj, "size",
                                  JS_NewInt64(ctx, st.st_size),
                                  JS_PROP_C_W_E);
#if !defined(_WIN32)
        JS_DefinePropertyValueStr(ctx, obj, "blocks",
                                  JS_NewInt64(ctx, st.st_blocks),
                                  JS_PROP_C_W_E);
#endif
#if defined(_WIN32)
        JS_DefinePropertyValueStr(ctx, obj, "atime",
                                  JS_NewInt64(ctx, (int64_t)st.st_atime * 1000),
                                  JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, obj, "mtime",
                                  JS_NewInt64(ctx, (int64_t)st.st_mtime * 1000),
                                  JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, obj, "ctime",
                                  JS_NewInt64(ctx, (int64_t)st.st_ctime * 1000),
                                  JS_PROP_C_W_E);
#elif defined(__APPLE__)
        JS_DefinePropertyValueStr(ctx, obj, "atime",
                                  JS_NewInt64(ctx, timespec_to_ms(&st.st_atimespec)),
                                  JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, obj, "mtime",
                                  JS_NewInt64(ctx, timespec_to_ms(&st.st_mtimespec)),
                                  JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, obj, "ctime",
                                  JS_NewInt64(ctx, timespec_to_ms(&st.st_ctimespec)),
                                  JS_PROP_C_W_E);
#else
        JS_DefinePropertyValueStr(ctx, obj, "atime",
                                  JS_NewInt64(ctx, timespec_to_ms(&st.st_atim)),
                                  JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, obj, "mtime",
                                  JS_NewInt64(ctx, timespec_to_ms(&st.st_mtim)),
                                  JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, obj, "ctime",
                                  JS_NewInt64(ctx, timespec_to_ms(&st.st_ctim)),
                                  JS_PROP_C_W_E);
#endif
    }
    return make_obj_error(ctx, obj, err);
}

#if !defined(_WIN32)
static void ms_to_timeval(struct timeval *tv, uint64_t v)
{
    tv->tv_sec = v / 1000;
    tv->tv_usec = (v % 1000) * 1000;
}
#endif

static JSValue js_os_utimes(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    const char *path;
    int64_t atime, mtime;
    int ret;

    if (JS_ToInt64(ctx, &atime, argv[1]))
        return JS_EXCEPTION;
    if (JS_ToInt64(ctx, &mtime, argv[2]))
        return JS_EXCEPTION;
    path = JS_ToCString(ctx, argv[0]);
    if (!path)
        return JS_EXCEPTION;
#if defined(_WIN32)
    {
        struct _utimbuf times;
        times.actime = atime / 1000;
        times.modtime = mtime / 1000;
        ret = js_get_errno(_utime(path, &times));
    }
#else
    {
        struct timeval times[2];
        ms_to_timeval(&times[0], atime);
        ms_to_timeval(&times[1], mtime);
        ret = js_get_errno(utimes(path, times));
    }
#endif
    JS_FreeCString(ctx, path);
    return JS_NewInt32(ctx, ret);
}

/* sleep(delay_ms) */
static JSValue js_os_sleep(JSContext *ctx, JSValueConst this_val,
                           int argc, JSValueConst *argv)
{
    int64_t delay;
    int ret;

    if (JS_ToInt64(ctx, &delay, argv[0]))
        return JS_EXCEPTION;
    if (delay < 0)
        delay = 0;
#if defined(_WIN32)
    {
        if (delay > INT32_MAX)
            delay = INT32_MAX;
        Sleep(delay);
        ret = 0;
    }
#else
    {
        struct timespec ts;

        ts.tv_sec = delay / 1000;
        ts.tv_nsec = (delay % 1000) * 1000000;
        ret = js_get_errno(nanosleep(&ts, NULL));
    }
#endif
    return JS_NewInt32(ctx, ret);
}

#if defined(_WIN32)
static char *realpath(const char *path, char *buf)
{
    if (!_fullpath(buf, path, PATH_MAX)) {
        errno = ENOENT;
        return NULL;
    } else {
        return buf;
    }
}
#endif

/* return [path, errorcode] */
static JSValue js_os_realpath(JSContext *ctx, JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    const char *path;
    char buf[PATH_MAX], *res;
    int err;

    path = JS_ToCString(ctx, argv[0]);
    if (!path)
        return JS_EXCEPTION;
    res = realpath(path, buf);
    JS_FreeCString(ctx, path);
    if (!res) {
        buf[0] = '\0';
        err = errno;
    } else {
        err = 0;
    }
    return make_string_error(ctx, buf, err);
}

#if !defined(_WIN32)
static JSValue js_os_symlink(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    const char *target, *linkpath;
    int err;

    target = JS_ToCString(ctx, argv[0]);
    if (!target)
        return JS_EXCEPTION;
    linkpath = JS_ToCString(ctx, argv[1]);
    if (!linkpath) {
        JS_FreeCString(ctx, target);
        return JS_EXCEPTION;
    }
    err = js_get_errno(symlink(target, linkpath));
    JS_FreeCString(ctx, target);
    JS_FreeCString(ctx, linkpath);
    return JS_NewInt32(ctx, err);
}

/* return [path, errorcode] */
static JSValue js_os_readlink(JSContext *ctx, JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    const char *path;
    char buf[PATH_MAX];
    int err;
    ssize_t res;

    path = JS_ToCString(ctx, argv[0]);
    if (!path)
        return JS_EXCEPTION;
    res = readlink(path, buf, sizeof(buf) - 1);
    if (res < 0) {
        buf[0] = '\0';
        err = errno;
    } else {
        buf[res] = '\0';
        err = 0;
    }
    JS_FreeCString(ctx, path);
    return make_string_error(ctx, buf, err);
}

static char **build_envp(JSContext *ctx, JSValueConst obj)
{
    uint32_t len, i;
    JSPropertyEnum *tab;
    char **envp, *pair;
    const char *key, *str;
    JSValue val;
    size_t key_len, str_len;

    if (JS_GetOwnPropertyNames(ctx, &tab, &len, obj,
                               JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) < 0)
        return NULL;
    envp = js_mallocz(ctx, sizeof(envp[0]) * ((size_t)len + 1));
    if (!envp)
        goto fail;
    for(i = 0; i < len; i++) {
        val = JS_GetProperty(ctx, obj, tab[i].atom);
        if (JS_IsException(val))
            goto fail;
        str = JS_ToCString(ctx, val);
        JS_FreeValue(ctx, val);
        if (!str)
            goto fail;
        key = JS_AtomToCString(ctx, tab[i].atom);
        if (!key) {
            JS_FreeCString(ctx, str);
            goto fail;
        }
        key_len = strlen(key);
        str_len = strlen(str);
        pair = js_malloc(ctx, key_len + str_len + 2);
        if (!pair) {
            JS_FreeCString(ctx, key);
            JS_FreeCString(ctx, str);
            goto fail;
        }
        memcpy(pair, key, key_len);
        pair[key_len] = '=';
        memcpy(pair + key_len + 1, str, str_len);
        pair[key_len + 1 + str_len] = '\0';
        envp[i] = pair;
        JS_FreeCString(ctx, key);
        JS_FreeCString(ctx, str);
    }
 done:
    JS_FreePropertyEnum(ctx, tab, len);
    return envp;
 fail:
    if (envp) {
        for(i = 0; i < len; i++)
            js_free(ctx, envp[i]);
        js_free(ctx, envp);
        envp = NULL;
    }
    goto done;
}

/* execvpe is not available on non GNU systems */
static int my_execvpe(const char *filename, char **argv, char **envp)
{
    char *path, *p, *p_next, *p1;
    char buf[PATH_MAX];
    size_t filename_len, path_len;
    BOOL eacces_error;

    filename_len = strlen(filename);
    if (filename_len == 0) {
        errno = ENOENT;
        return -1;
    }
    if (strchr(filename, '/'))
        return execve(filename, argv, envp);

    path = getenv("PATH");
    if (!path)
        path = (char *)"/bin:/usr/bin";
    eacces_error = FALSE;
    p = path;
    for(p = path; p != NULL; p = p_next) {
        p1 = strchr(p, ':');
        if (!p1) {
            p_next = NULL;
            path_len = strlen(p);
        } else {
            p_next = p1 + 1;
            path_len = p1 - p;
        }
        /* path too long */
        if ((path_len + 1 + filename_len + 1) > PATH_MAX)
            continue;
        memcpy(buf, p, path_len);
        buf[path_len] = '/';
        memcpy(buf + path_len + 1, filename, filename_len);
        buf[path_len + 1 + filename_len] = '\0';

        execve(buf, argv, envp);

        switch(errno) {
        case EACCES:
            eacces_error = TRUE;
            break;
        case ENOENT:
        case ENOTDIR:
            break;
        default:
            return -1;
        }
    }
    if (eacces_error)
        errno = EACCES;
    return -1;
}

/* exec(args[, options]) -> exitcode */
static JSValue js_os_exec(JSContext *ctx, JSValueConst this_val,
                          int argc, JSValueConst *argv)
{
    JSValueConst options, args = argv[0];
    JSValue val, ret_val;
    const char **exec_argv, *file = NULL, *str, *cwd = NULL;
    char **envp = environ;
    uint32_t exec_argc, i;
    int ret, pid, status;
    BOOL block_flag = TRUE, use_path = TRUE;
    static const char *std_name[3] = { "stdin", "stdout", "stderr" };
    int std_fds[3];
    uint32_t uid = -1, gid = -1;

    val = JS_GetPropertyStr(ctx, args, "length");
    if (JS_IsException(val))
        return JS_EXCEPTION;
    ret = JS_ToUint32(ctx, &exec_argc, val);
    JS_FreeValue(ctx, val);
    if (ret)
        return JS_EXCEPTION;
    /* arbitrary limit to avoid overflow */
    if (exec_argc < 1 || exec_argc > 65535) {
        return JS_ThrowTypeError(ctx, "invalid number of arguments");
    }
    exec_argv = js_mallocz(ctx, sizeof(exec_argv[0]) * (exec_argc + 1));
    if (!exec_argv)
        return JS_EXCEPTION;
    for(i = 0; i < exec_argc; i++) {
        val = JS_GetPropertyUint32(ctx, args, i);
        if (JS_IsException(val))
            goto exception;
        str = JS_ToCString(ctx, val);
        JS_FreeValue(ctx, val);
        if (!str)
            goto exception;
        exec_argv[i] = str;
    }
    exec_argv[exec_argc] = NULL;

    for(i = 0; i < 3; i++)
        std_fds[i] = i;

    /* get the options, if any */
    if (argc >= 2) {
        options = argv[1];

        if (get_bool_option(ctx, &block_flag, options, "block"))
            goto exception;
        if (get_bool_option(ctx, &use_path, options, "usePath"))
            goto exception;

        val = JS_GetPropertyStr(ctx, options, "file");
        if (JS_IsException(val))
            goto exception;
        if (!JS_IsUndefined(val)) {
            file = JS_ToCString(ctx, val);
            JS_FreeValue(ctx, val);
            if (!file)
                goto exception;
        }

        val = JS_GetPropertyStr(ctx, options, "cwd");
        if (JS_IsException(val))
            goto exception;
        if (!JS_IsUndefined(val)) {
            cwd = JS_ToCString(ctx, val);
            JS_FreeValue(ctx, val);
            if (!cwd)
                goto exception;
        }

        /* stdin/stdout/stderr handles */
        for(i = 0; i < 3; i++) {
            val = JS_GetPropertyStr(ctx, options, std_name[i]);
            if (JS_IsException(val))
                goto exception;
            if (!JS_IsUndefined(val)) {
                int fd;
                ret = JS_ToInt32(ctx, &fd, val);
                JS_FreeValue(ctx, val);
                if (ret)
                    goto exception;
                std_fds[i] = fd;
            }
        }

        val = JS_GetPropertyStr(ctx, options, "env");
        if (JS_IsException(val))
            goto exception;
        if (!JS_IsUndefined(val)) {
            envp = build_envp(ctx, val);
            JS_FreeValue(ctx, val);
            if (!envp)
                goto exception;
        }

        val = JS_GetPropertyStr(ctx, options, "uid");
        if (JS_IsException(val))
            goto exception;
        if (!JS_IsUndefined(val)) {
            ret = JS_ToUint32(ctx, &uid, val);
            JS_FreeValue(ctx, val);
            if (ret)
                goto exception;
        }

        val = JS_GetPropertyStr(ctx, options, "gid");
        if (JS_IsException(val))
            goto exception;
        if (!JS_IsUndefined(val)) {
            ret = JS_ToUint32(ctx, &gid, val);
            JS_FreeValue(ctx, val);
            if (ret)
                goto exception;
        }
    }

    pid = fork();
    if (pid < 0) {
        JS_ThrowTypeError(ctx, "fork error");
        goto exception;
    }
    if (pid == 0) {
        /* child */

        /* remap the stdin/stdout/stderr handles if necessary */
        for(i = 0; i < 3; i++) {
            if (std_fds[i] != i) {
                if (dup2(std_fds[i], i) < 0)
                    _exit(127);
            }
        }
#if defined(HAVE_CLOSEFROM)
        /* closefrom() is available on many recent unix systems:
           Linux with glibc 2.34+, Solaris 9+, FreeBSD 7.3+,
           NetBSD 3.0+, OpenBSD 3.5+.
           Linux with the musl libc and macOS don't have it.
         */

        closefrom(3);
#else
        {
            /* Close the file handles manually, limit to 1024 to avoid
               costly loop on linux Alpine where sysconf(_SC_OPEN_MAX)
               returns a huge value 1048576.
               Patch inspired by nicolas-duteil-nova. See also:
               https://stackoverflow.com/questions/73229353/
               https://stackoverflow.com/questions/899038/#918469
             */
            int fd_max = min_int(sysconf(_SC_OPEN_MAX), 1024);
            for(i = 3; i < fd_max; i++)
                close(i);
        }
#endif
        if (cwd) {
            if (chdir(cwd) < 0)
                _exit(127);
        }
        if (gid != -1) {
            if (setgid(gid) < 0)
                _exit(127);
        }
        if (uid != -1) {
            if (setuid(uid) < 0)
                _exit(127);
        }

        if (!file)
            file = exec_argv[0];
        if (use_path)
            ret = my_execvpe(file, (char **)exec_argv, envp);
        else
            ret = execve(file, (char **)exec_argv, envp);
        _exit(127);
    }
    /* parent */
    if (block_flag) {
        for(;;) {
            ret = waitpid(pid, &status, 0);
            if (ret == pid) {
                if (WIFEXITED(status)) {
                    ret = WEXITSTATUS(status);
                    break;
                } else if (WIFSIGNALED(status)) {
                    ret = -WTERMSIG(status);
                    break;
                }
            }
        }
    } else {
        ret = pid;
    }
    ret_val = JS_NewInt32(ctx, ret);
 done:
    JS_FreeCString(ctx, file);
    JS_FreeCString(ctx, cwd);
    for(i = 0; i < exec_argc; i++)
        JS_FreeCString(ctx, exec_argv[i]);
    js_free(ctx, exec_argv);
    if (envp && envp != environ) {
        char **p;
        p = envp;
        while (*p != NULL) {
            js_free(ctx, *p);
            p++;
        }
        js_free(ctx, envp);
    }
    return ret_val;
 exception:
    ret_val = JS_EXCEPTION;
    goto done;
}

/* getpid() -> pid */
static JSValue js_os_getpid(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    return JS_NewInt32(ctx, getpid());
}

/* waitpid(pid, block) -> [pid, status] */
static JSValue js_os_waitpid(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    int pid, status, options, ret;
    JSValue obj;

    if (JS_ToInt32(ctx, &pid, argv[0]))
        return JS_EXCEPTION;
    if (JS_ToInt32(ctx, &options, argv[1]))
        return JS_EXCEPTION;

    ret = waitpid(pid, &status, options);
    if (ret < 0) {
        ret = -errno;
        status = 0;
    }

    obj = JS_NewArray(ctx);
    if (JS_IsException(obj))
        return obj;
    JS_DefinePropertyValueUint32(ctx, obj, 0, JS_NewInt32(ctx, ret),
                                 JS_PROP_C_W_E);
    JS_DefinePropertyValueUint32(ctx, obj, 1, JS_NewInt32(ctx, status),
                                 JS_PROP_C_W_E);
    return obj;
}

/* pipe() -> [read_fd, write_fd] or null if error */
static JSValue js_os_pipe(JSContext *ctx, JSValueConst this_val,
                          int argc, JSValueConst *argv)
{
    int pipe_fds[2], ret;
    JSValue obj;

    ret = pipe(pipe_fds);
    if (ret < 0)
        return JS_NULL;
    obj = JS_NewArray(ctx);
    if (JS_IsException(obj))
        return obj;
    JS_DefinePropertyValueUint32(ctx, obj, 0, JS_NewInt32(ctx, pipe_fds[0]),
                                 JS_PROP_C_W_E);
    JS_DefinePropertyValueUint32(ctx, obj, 1, JS_NewInt32(ctx, pipe_fds[1]),
                                 JS_PROP_C_W_E);
    return obj;
}

/* kill(pid, sig) */
static JSValue js_os_kill(JSContext *ctx, JSValueConst this_val,
                          int argc, JSValueConst *argv)
{
    int pid, sig, ret;

    if (JS_ToInt32(ctx, &pid, argv[0]))
        return JS_EXCEPTION;
    if (JS_ToInt32(ctx, &sig, argv[1]))
        return JS_EXCEPTION;
    ret = js_get_errno(kill(pid, sig));
    return JS_NewInt32(ctx, ret);
}

/* dup(fd) */
static JSValue js_os_dup(JSContext *ctx, JSValueConst this_val,
                         int argc, JSValueConst *argv)
{
    int fd, ret;

    if (JS_ToInt32(ctx, &fd, argv[0]))
        return JS_EXCEPTION;
    ret = js_get_errno(dup(fd));
    return JS_NewInt32(ctx, ret);
}

/* dup2(fd) */
static JSValue js_os_dup2(JSContext *ctx, JSValueConst this_val,
                         int argc, JSValueConst *argv)
{
    int fd, fd2, ret;

    if (JS_ToInt32(ctx, &fd, argv[0]))
        return JS_EXCEPTION;
    if (JS_ToInt32(ctx, &fd2, argv[1]))
        return JS_EXCEPTION;
    ret = js_get_errno(dup2(fd, fd2));
    return JS_NewInt32(ctx, ret);
}

#endif /* !_WIN32 */

#ifdef USE_WORKER

/* Worker */

typedef struct {
    JSWorkerMessagePipe *recv_pipe;
    JSWorkerMessagePipe *send_pipe;
    JSWorkerMessageHandler *msg_handler;
} JSWorkerData;

typedef struct {
    char *filename; /* module filename */
    char *basename; /* module base name */
    JSWorkerMessagePipe *recv_pipe, *send_pipe;
    int strip_flags;
} WorkerFuncArgs;

typedef struct {
    int ref_count;
    uint64_t buf[0];
} JSSABHeader;

static JSClassID js_worker_class_id;
static JSContext *(*js_worker_new_context_func)(JSRuntime *rt);

static int atomic_add_int(int *ptr, int v)
{
    return atomic_fetch_add((_Atomic(uint32_t) *)ptr, v) + v;
}

/* shared array buffer allocator */
static void *js_sab_alloc(void *opaque, size_t size)
{
    JSSABHeader *sab;
    sab = malloc(sizeof(JSSABHeader) + size);
    if (!sab)
        return NULL;
    sab->ref_count = 1;
    return sab->buf;
}

static void js_sab_free(void *opaque, void *ptr)
{
    JSSABHeader *sab;
    int ref_count;
    sab = (JSSABHeader *)((uint8_t *)ptr - sizeof(JSSABHeader));
    ref_count = atomic_add_int(&sab->ref_count, -1);
    assert(ref_count >= 0);
    if (ref_count == 0) {
        free(sab);
    }
}

static void js_sab_dup(void *opaque, void *ptr)
{
    JSSABHeader *sab;
    sab = (JSSABHeader *)((uint8_t *)ptr - sizeof(JSSABHeader));
    atomic_add_int(&sab->ref_count, 1);
}

static JSWorkerMessagePipe *js_new_message_pipe(void)
{
    JSWorkerMessagePipe *ps;

    ps = malloc(sizeof(*ps));
    if (!ps)
        return NULL;
    if (js_waker_init(&ps->waker)) {
        free(ps);
        return NULL;
    }
    ps->ref_count = 1;
    init_list_head(&ps->msg_queue);
    pthread_mutex_init(&ps->mutex, NULL);
    return ps;
}

static JSWorkerMessagePipe *js_dup_message_pipe(JSWorkerMessagePipe *ps)
{
    atomic_add_int(&ps->ref_count, 1);
    return ps;
}

static void js_free_message(JSWorkerMessage *msg)
{
    size_t i;
    /* free the SAB */
    for(i = 0; i < msg->sab_tab_len; i++) {
        js_sab_free(NULL, msg->sab_tab[i]);
    }
    free(msg->sab_tab);
    free(msg->data);
    free(msg);
}

static void js_free_message_pipe(JSWorkerMessagePipe *ps)
{
    struct list_head *el, *el1;
    JSWorkerMessage *msg;
    int ref_count;

    if (!ps)
        return;

    ref_count = atomic_add_int(&ps->ref_count, -1);
    assert(ref_count >= 0);
    if (ref_count == 0) {
        list_for_each_safe(el, el1, &ps->msg_queue) {
            msg = list_entry(el, JSWorkerMessage, link);
            js_free_message(msg);
        }
        pthread_mutex_destroy(&ps->mutex);
        js_waker_close(&ps->waker);
        free(ps);
    }
}

static void js_free_port(JSRuntime *rt, JSWorkerMessageHandler *port)
{
    if (port) {
        js_free_message_pipe(port->recv_pipe);
        JS_FreeValueRT(rt, port->on_message_func);
        if (port->link.prev)
            list_del(&port->link);
        js_free_rt(rt, port);
    }
}

static void js_worker_finalizer(JSRuntime *rt, JSValue val)
{
    JSWorkerData *worker = JS_GetOpaque(val, js_worker_class_id);
    if (worker) {
        js_free_message_pipe(worker->recv_pipe);
        js_free_message_pipe(worker->send_pipe);
        js_free_port(rt, worker->msg_handler);
        js_free_rt(rt, worker);
    }
}

static void js_worker_mark(JSRuntime *rt, JSValueConst val,
                           JS_MarkFunc *mark_func)
{
    JSWorkerData *worker = JS_GetOpaque(val, js_worker_class_id);
    if (worker) {
        JSWorkerMessageHandler *port = worker->msg_handler;
        if (port) {
            JS_MarkValue(rt, port->on_message_func, mark_func);
        }
    }
}

static JSClassDef js_worker_class = {
    "Worker",
    .finalizer = js_worker_finalizer,
    .gc_mark = js_worker_mark,
};

static void *worker_func(void *opaque)
{
    WorkerFuncArgs *args = opaque;
    JSRuntime *rt;
    JSThreadState *ts;
    JSContext *ctx;
    JSValue val;

    rt = JS_NewRuntime();
    if (rt == NULL) {
        fprintf(stderr, "JS_NewRuntime failure");
        exit(1);
    }
    JS_SetStripInfo(rt, args->strip_flags);
    js_std_init_handlers(rt);

    JS_SetModuleLoaderFunc2(rt, NULL, js_module_loader, js_module_check_attributes, NULL);

    /* set the pipe to communicate with the parent */
    ts = JS_GetRuntimeOpaque(rt);
    ts->recv_pipe = args->recv_pipe;
    ts->send_pipe = args->send_pipe;

    /* function pointer to avoid linking the whole JS_NewContext() if
       not needed */
    ctx = js_worker_new_context_func(rt);
    if (ctx == NULL) {
        fprintf(stderr, "JS_NewContext failure");
    }

    JS_SetCanBlock(rt, TRUE);

    js_std_add_helpers(ctx, -1, NULL);

    val = JS_LoadModule(ctx, args->basename, args->filename);
    free(args->filename);
    free(args->basename);
    free(args);
    val = js_std_await(ctx, val);
    if (JS_IsException(val))
        js_std_dump_error(ctx);
    JS_FreeValue(ctx, val);

    js_std_loop(ctx);

    JS_FreeContext(ctx);
    js_std_free_handlers(rt);
    JS_FreeRuntime(rt);
    return NULL;
}

static JSValue js_worker_ctor_internal(JSContext *ctx, JSValueConst new_target,
                                       JSWorkerMessagePipe *recv_pipe,
                                       JSWorkerMessagePipe *send_pipe)
{
    JSValue obj = JS_UNDEFINED, proto;
    JSWorkerData *s;

    /* create the object */
    if (JS_IsUndefined(new_target)) {
        proto = JS_GetClassProto(ctx, js_worker_class_id);
    } else {
        proto = JS_GetPropertyStr(ctx, new_target, "prototype");
        if (JS_IsException(proto))
            goto fail;
    }
    obj = JS_NewObjectProtoClass(ctx, proto, js_worker_class_id);
    JS_FreeValue(ctx, proto);
    if (JS_IsException(obj))
        goto fail;
    s = js_mallocz(ctx, sizeof(*s));
    if (!s)
        goto fail;
    s->recv_pipe = js_dup_message_pipe(recv_pipe);
    s->send_pipe = js_dup_message_pipe(send_pipe);

    JS_SetOpaque(obj, s);
    return obj;
 fail:
    JS_FreeValue(ctx, obj);
    return JS_EXCEPTION;
}

static JSValue js_worker_ctor(JSContext *ctx, JSValueConst new_target,
                              int argc, JSValueConst *argv)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    WorkerFuncArgs *args = NULL;
    pthread_t tid;
    pthread_attr_t attr;
    JSValue obj = JS_UNDEFINED;
    int ret;
    const char *filename = NULL, *basename;
    JSAtom basename_atom;

    /* XXX: in order to avoid problems with resource liberation, we
       don't support creating workers inside workers */
    if (!is_main_thread(rt))
        return JS_ThrowTypeError(ctx, "cannot create a worker inside a worker");

    /* base name, assuming the calling function is a normal JS
       function */
    basename_atom = JS_GetScriptOrModuleName(ctx, 1);
    if (basename_atom == JS_ATOM_NULL) {
        return JS_ThrowTypeError(ctx, "could not determine calling script or module name");
    }
    basename = JS_AtomToCString(ctx, basename_atom);
    JS_FreeAtom(ctx, basename_atom);
    if (!basename)
        goto fail;

    /* module name */
    filename = JS_ToCString(ctx, argv[0]);
    if (!filename)
        goto fail;

    args = malloc(sizeof(*args));
    if (!args)
        goto oom_fail;
    memset(args, 0, sizeof(*args));
    args->filename = strdup(filename);
    args->basename = strdup(basename);

    /* ports */
    args->recv_pipe = js_new_message_pipe();
    if (!args->recv_pipe)
        goto oom_fail;
    args->send_pipe = js_new_message_pipe();
    if (!args->send_pipe)
        goto oom_fail;

    args->strip_flags = JS_GetStripInfo(rt);
    
    obj = js_worker_ctor_internal(ctx, new_target,
                                  args->send_pipe, args->recv_pipe);
    if (JS_IsException(obj))
        goto fail;

    pthread_attr_init(&attr);
    /* no join at the end */
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    ret = pthread_create(&tid, &attr, worker_func, args);
    pthread_attr_destroy(&attr);
    if (ret != 0) {
        JS_ThrowTypeError(ctx, "could not create worker");
        goto fail;
    }
    JS_FreeCString(ctx, basename);
    JS_FreeCString(ctx, filename);
    return obj;
 oom_fail:
    JS_ThrowOutOfMemory(ctx);
 fail:
    JS_FreeCString(ctx, basename);
    JS_FreeCString(ctx, filename);
    if (args) {
        free(args->filename);
        free(args->basename);
        js_free_message_pipe(args->recv_pipe);
        js_free_message_pipe(args->send_pipe);
        free(args);
    }
    JS_FreeValue(ctx, obj);
    return JS_EXCEPTION;
}

static JSValue js_worker_postMessage(JSContext *ctx, JSValueConst this_val,
                                     int argc, JSValueConst *argv)
{
    JSWorkerData *worker = JS_GetOpaque2(ctx, this_val, js_worker_class_id);
    JSWorkerMessagePipe *ps;
    size_t data_len, sab_tab_len, i;
    uint8_t *data;
    JSWorkerMessage *msg;
    uint8_t **sab_tab;

    if (!worker)
        return JS_EXCEPTION;

    data = JS_WriteObject2(ctx, &data_len, argv[0],
                           JS_WRITE_OBJ_SAB | JS_WRITE_OBJ_REFERENCE,
                           &sab_tab, &sab_tab_len);
    if (!data)
        return JS_EXCEPTION;

    msg = malloc(sizeof(*msg));
    if (!msg)
        goto fail;
    msg->data = NULL;
    msg->sab_tab = NULL;

    /* must reallocate because the allocator may be different */
    msg->data = malloc(data_len);
    if (!msg->data)
        goto fail;
    memcpy(msg->data, data, data_len);
    msg->data_len = data_len;

    if (sab_tab_len > 0) {
        msg->sab_tab = malloc(sizeof(msg->sab_tab[0]) * sab_tab_len);
        if (!msg->sab_tab)
            goto fail;
        memcpy(msg->sab_tab, sab_tab, sizeof(msg->sab_tab[0]) * sab_tab_len);
    }
    msg->sab_tab_len = sab_tab_len;

    js_free(ctx, data);
    js_free(ctx, sab_tab);

    /* increment the SAB reference counts */
    for(i = 0; i < msg->sab_tab_len; i++) {
        js_sab_dup(NULL, msg->sab_tab[i]);
    }

    ps = worker->send_pipe;
    pthread_mutex_lock(&ps->mutex);
    /* indicate that data is present */
    if (list_empty(&ps->msg_queue))
        js_waker_signal(&ps->waker);
    list_add_tail(&msg->link, &ps->msg_queue);
    pthread_mutex_unlock(&ps->mutex);
    return JS_UNDEFINED;
 fail:
    if (msg) {
        free(msg->data);
        free(msg->sab_tab);
        free(msg);
    }
    js_free(ctx, data);
    js_free(ctx, sab_tab);
    return JS_EXCEPTION;

}

static JSValue js_worker_set_onmessage(JSContext *ctx, JSValueConst this_val,
                                   JSValueConst func)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    JSWorkerData *worker = JS_GetOpaque2(ctx, this_val, js_worker_class_id);
    JSWorkerMessageHandler *port;

    if (!worker)
        return JS_EXCEPTION;

    port = worker->msg_handler;
    if (JS_IsNull(func)) {
        if (port) {
            js_free_port(rt, port);
            worker->msg_handler = NULL;
        }
    } else {
        if (!JS_IsFunction(ctx, func))
            return JS_ThrowTypeError(ctx, "not a function");
        if (!port) {
            port = js_mallocz(ctx, sizeof(*port));
            if (!port)
                return JS_EXCEPTION;
            port->recv_pipe = js_dup_message_pipe(worker->recv_pipe);
            port->on_message_func = JS_NULL;
            list_add_tail(&port->link, &ts->port_list);
            worker->msg_handler = port;
        }
        JS_FreeValue(ctx, port->on_message_func);
        port->on_message_func = JS_DupValue(ctx, func);
    }
    return JS_UNDEFINED;
}

static JSValue js_worker_get_onmessage(JSContext *ctx, JSValueConst this_val)
{
    JSWorkerData *worker = JS_GetOpaque2(ctx, this_val, js_worker_class_id);
    JSWorkerMessageHandler *port;
    if (!worker)
        return JS_EXCEPTION;
    port = worker->msg_handler;
    if (port) {
        return JS_DupValue(ctx, port->on_message_func);
    } else {
        return JS_NULL;
    }
}

static const JSCFunctionListEntry js_worker_proto_funcs[] = {
    JS_CFUNC_DEF("postMessage", 1, js_worker_postMessage ),
    JS_CGETSET_DEF("onmessage", js_worker_get_onmessage, js_worker_set_onmessage ),
};

#endif /* USE_WORKER */

void js_std_set_worker_new_context_func(JSContext *(*func)(JSRuntime *rt))
{
#ifdef USE_WORKER
    js_worker_new_context_func = func;
#endif
}

#if defined(_WIN32)
#define OS_PLATFORM "win32"
#elif defined(__APPLE__)
#define OS_PLATFORM "darwin"
#elif defined(__EMSCRIPTEN__)
#define OS_PLATFORM "js"
#else
#define OS_PLATFORM "linux"
#endif

#if USE_NETWORK
/* ---- socket API ---- */

/* return a promise already settled with the integer 'val' */
static JSValue js_promise_settled(JSContext *ctx, BOOL is_reject, int val)
{
    JSValue promise, resolving_funcs[2], arg = JS_NewInt32(ctx, val);

    promise = JS_NewPromiseCapability(ctx, resolving_funcs);
    if (JS_IsException(promise)) {
        JS_FreeValue(ctx, arg);
        return JS_EXCEPTION;
    }
    js_call_settle(ctx, resolving_funcs[is_reject], arg);
    JS_FreeValue(ctx, resolving_funcs[0]);
    JS_FreeValue(ctx, resolving_funcs[1]);
    JS_FreeValue(ctx, arg);
    return promise;
}

static JSValue js_os_socket(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    int domain, type, protocol = 0;
    intptr_t sockfd;
    ssize_t err;

    if (JS_ToInt32(ctx, &domain, argv[0]))
        return JS_EXCEPTION;
    if (JS_ToInt32(ctx, &type, argv[1]))
        return JS_EXCEPTION;
    if (argc > 2 && !JS_IsUndefined(argv[2]) && JS_ToInt32(ctx, &protocol, argv[2]))
        return JS_EXCEPTION;
    sockfd = socket(domain, type, protocol);
    err = js_get_sockerrno(sockfd);
    if (err < 0)
        return JS_NewInt64(ctx, err);
    /* sockets are non-blocking so async operations never stall the loop */
    err = js_sock_setup(sockfd);
    if (err < 0) {
        js_sock_close(sockfd);
        return JS_NewInt64(ctx, err);
    }
    if (js_os_sock_register(rt, sockfd) < 0) {
        js_sock_close(sockfd);
        return JS_NewInt64(ctx, -ENOMEM);
    }
    return JS_NewInt64(ctx, sockfd);
}

static JSValue js_os_get_setsockopt(JSContext *ctx, JSValueConst this_val,
                                    int argc, JSValueConst *argv, int magic)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    int optname, level = SOL_SOCKET;
    int64_t sockfd;
    ssize_t err;
    size_t size;
    uint8_t *buf;

    if (JS_ToInt64(ctx, &sockfd, argv[0]))
        return JS_EXCEPTION;
    /* unknown handles report -EBADF, same as the async operations */
    if (!js_os_sock_lookup(ts, (intptr_t)sockfd))
        return JS_NewInt32(ctx, -EBADF);
    if (JS_ToInt32(ctx, &optname, argv[1]))
        return JS_EXCEPTION;
    if (argc > 3 && !JS_IsUndefined(argv[3]) && JS_ToInt32(ctx, &level, argv[3]))
        return JS_EXCEPTION;
    buf = JS_GetArrayBuffer(ctx, &size, argv[2]);
    if (!buf)
        return JS_EXCEPTION;
    if (size == 0) {
        /* empty buffers are silently ignored by some stacks: make it an error */
        return JS_NewInt32(ctx, -EINVAL);
    }
    if (magic) {
        err = js_get_sockerrno(setsockopt(JS_SOCK(sockfd), level, optname,
                                          (const char *)buf, (socklen_t)size));
    } else {
        socklen_t optlen = (socklen_t)size;
        err = js_get_sockerrno(getsockopt(JS_SOCK(sockfd), level, optname,
                                          (char *)buf, &optlen));
        if (err >= 0)
            err = optlen;
    }
    return JS_NewInt64(ctx, err);
}

static JSValue js_os_getname(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv, int magic)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    int64_t sockfd;
    struct sockaddr_storage addr;
    socklen_t addr_len = sizeof(addr);
    ssize_t err;

    if (JS_ToInt64(ctx, &sockfd, argv[0]))
        return JS_EXCEPTION;
    /* unknown handles report -EBADF, same as the async operations */
    if (!js_os_sock_lookup(ts, (intptr_t)sockfd))
        return JS_NewInt32(ctx, -EBADF);
    memset(&addr, 0, sizeof(addr));
    if (magic)
        err = js_get_sockerrno(getpeername(JS_SOCK(sockfd), (struct sockaddr *)&addr, &addr_len));
    else
        err = js_get_sockerrno(getsockname(JS_SOCK(sockfd), (struct sockaddr *)&addr, &addr_len));
    if (err < 0)
        return JS_NewInt64(ctx, err);
    return JS_ToSockaddrObj(ctx, &addr);
}

static JSValue js_os_bind(JSContext *ctx, JSValueConst this_val,
                          int argc, JSValueConst *argv)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    int64_t sockfd;
    struct sockaddr_storage addr;
    ssize_t err;

    if (JS_ToInt64(ctx, &sockfd, argv[0]))
        return JS_EXCEPTION;
    /* unknown handles report -EBADF, same as the async operations */
    if (!js_os_sock_lookup(ts, (intptr_t)sockfd))
        return JS_NewInt32(ctx, -EBADF);
    if (JS_ToSockaddrStruct(ctx, argv[1], &addr, (intptr_t)sockfd))
        return JS_EXCEPTION;
    err = js_get_sockerrno(bind(JS_SOCK(sockfd), (struct sockaddr *)&addr,
                                js_sockaddr_len(&addr)));
    return JS_NewInt64(ctx, err);
}

static JSValue js_os_listen(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    int64_t sockfd;
    int backlog = SOMAXCONN;
    ssize_t err;

    if (JS_ToInt64(ctx, &sockfd, argv[0]))
        return JS_EXCEPTION;
    /* unknown handles report -EBADF, same as the async operations */
    if (!js_os_sock_lookup(ts, (intptr_t)sockfd))
        return JS_NewInt32(ctx, -EBADF);
    if (argc > 1 && !JS_IsUndefined(argv[1]) && JS_ToInt32(ctx, &backlog, argv[1]))
        return JS_EXCEPTION;
    err = js_get_sockerrno(listen(JS_SOCK(sockfd), backlog));
    return JS_NewInt64(ctx, err);
}

static JSValue js_os_shutdown(JSContext *ctx, JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    int64_t sockfd;
    int how;
    ssize_t err;

    if (JS_ToInt64(ctx, &sockfd, argv[0]))
        return JS_EXCEPTION;
    /* unknown handles report -EBADF, same as the async operations */
    if (!js_os_sock_lookup(ts, (intptr_t)sockfd))
        return JS_NewInt32(ctx, -EBADF);
    if (JS_ToInt32(ctx, &how, argv[1]))
        return JS_EXCEPTION;
    err = js_get_sockerrno(shutdown(JS_SOCK(sockfd), how));
    return JS_NewInt64(ctx, err);
}

/* accept() and connect() share the promise/handler setup */
static JSValue js_os_connect_accept(JSContext *ctx, JSValueConst this_val,
                                    int argc, JSValueConst *argv, int magic)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    int64_t sockfd;
    JSOSSockHandler *sh;
    JSValue promise, resolving_funcs[2], val;
    ssize_t err;

    if (JS_ToInt64(ctx, &sockfd, argv[0]))
        return JS_EXCEPTION;
    /* only handles created by this runtime can be polled: an unknown handle
       would be passed to WSAPoll and could wedge the whole event loop */
    if (!js_os_sock_lookup(ts, (intptr_t)sockfd))
        return js_promise_settled(ctx, TRUE, -EBADF);
    sh = js_mallocz(ctx, sizeof(*sh));
    if (!sh)
        return JS_EXCEPTION;
    sh->sockfd = (intptr_t)sockfd;
    sh->magic = magic;
    sh->bufval = JS_NULL;
    sh->resolve = JS_NULL;
    sh->reject = JS_NULL;

    if (magic == MAGIC_SOCKET_CONNECT) {
        struct sockaddr_storage addr;
        if (JS_ToSockaddrStruct(ctx, argv[1], &addr, (intptr_t)sockfd))
            goto fail;
        memcpy(&sh->sockaddr, &addr, sizeof(addr));
    }

    promise = JS_NewPromiseCapability(ctx, resolving_funcs);
    if (JS_IsException(promise))
        goto fail;
    sh->resolve = JS_DupValue(ctx, resolving_funcs[0]);
    sh->reject = JS_DupValue(ctx, resolving_funcs[1]);
    JS_FreeValue(ctx, resolving_funcs[0]);
    JS_FreeValue(ctx, resolving_funcs[1]);

    if (magic == MAGIC_SOCKET_ACCEPT) {
        list_add_tail(&sh->link, &ts->os_sock_handlers);
        return promise;
    }

    /* CONNECT: immediate success resolves now, in-progress stays pending,
       immediate failure rejects the promise (never a synchronous throw) */
    for (;;) {
        if (connect(JS_SOCK(sockfd), (struct sockaddr *)&sh->sockaddr,
                    js_sockaddr_len(&sh->sockaddr)) == 0)
            break; /* connected */
        err = js_get_sockerrno(-1);
        if (err == -EINTR)
            continue; /* interrupted by a signal: retry the connect */
        if (err == -JS_EISCONN)
            break; /* a connect() started earlier completed meanwhile */
        /* EALREADY: a connect() is already in progress on this socket:
           wait for writability like the regular in-progress case */
        if (JS_SOCK_INPROGRESS(err) || err == -JS_EALREADY) {
            list_add_tail(&sh->link, &ts->os_sock_handlers);
            return promise;
        }
        /* immediate failure: reject the promise */
        val = JS_NewInt64(ctx, err);
        js_call_settle(ctx, sh->reject, val);
        JS_FreeValue(ctx, val);
        JS_FreeValueRT(rt, sh->resolve);
        JS_FreeValueRT(rt, sh->reject);
        js_free_rt(rt, sh);
        return promise;
    }
    /* connected */
    val = JS_NewInt32(ctx, 0);
    js_call_settle(ctx, sh->resolve, val);
    JS_FreeValue(ctx, val);
    JS_FreeValueRT(rt, sh->resolve);
    JS_FreeValueRT(rt, sh->reject);
    js_free_rt(rt, sh);
    return promise;
fail:
    JS_FreeValueRT(rt, sh->resolve);
    JS_FreeValueRT(rt, sh->reject);
    js_free_rt(rt, sh);
    return JS_EXCEPTION;
}

/* recv/send/recvfrom/sendto share buffer/length/offset/flags parsing */
static JSValue js_os_recv_send(JSContext *ctx, JSValueConst this_val,
                               int argc, JSValueConst *argv, int magic)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    int64_t sockfd;
    uint64_t length, offset;
    size_t size;
    uint8_t *buf;
    int flags = 0;
    BOOL is_send = (magic == MAGIC_SOCKET_SEND || magic == MAGIC_SOCKET_SENDTO);
    BOOL has_length;
    JSOSSockHandler *sh;
    JSValue promise, resolving_funcs[2] = { JS_NULL, JS_NULL };
    int buf_arg = (magic == MAGIC_SOCKET_SENDTO) ? 2 : 1;

    if (JS_ToInt64(ctx, &sockfd, argv[0]))
        return JS_EXCEPTION;
    /* only handles created by this runtime can be polled: an unknown handle
       would be passed to WSAPoll and could wedge the whole event loop */
    if (!js_os_sock_lookup(ts, (intptr_t)sockfd))
        return js_promise_settled(ctx, TRUE, -EBADF);
    buf = JS_GetArrayBuffer(ctx, &size, argv[buf_arg]);
    if (!buf)
        return JS_EXCEPTION;
    offset = 0;
    has_length = (argc > buf_arg + 1 && !JS_IsUndefined(argv[buf_arg + 1]));
    if (has_length && JS_ToIndex(ctx, &length, argv[buf_arg + 1]))
        return JS_EXCEPTION;
    if (argc > buf_arg + 2 && !JS_IsUndefined(argv[buf_arg + 2]) &&
        JS_ToIndex(ctx, &offset, argv[buf_arg + 2]))
        return JS_EXCEPTION;
    if (argc > buf_arg + 3 && !JS_IsUndefined(argv[buf_arg + 3]) &&
        JS_ToInt32(ctx, &flags, argv[buf_arg + 3]))
        return JS_EXCEPTION;
#if defined(_WIN32)
    if (!is_send && (flags & MSG_OOB)) {
        /* WSAPoll has no POLLPRI: watching POLLIN instead would starve the
           loop on spurious readiness (only in-band data readable), so OOB
           recvs are refused; urgent data is POSIX-only here */
        return js_promise_settled(ctx, TRUE, -JS_EOPNOTSUPP);
    }
#endif
    /* length defaults to the rest of the buffer from offset */
    if (!has_length)
        length = offset < size ? size - offset : 0;
    /* the range must lie inside the buffer */
    if (offset > size || length > size - offset)
        return JS_ThrowRangeError(ctx, "recv/send array buffer overflow");
    if (length == 0) {
        /* recv returning 0 means end of stream: an empty read is refused */
        if (!is_send)
            return JS_ThrowRangeError(ctx, "length must be greater than 0");
        /* nothing to write: complete now instead of waiting for writability */
        return js_promise_settled(ctx, FALSE, 0);
    }

    sh = js_mallocz(ctx, sizeof(*sh));
    if (!sh)
        return JS_EXCEPTION;
    sh->sockfd = (intptr_t)sockfd;
    sh->magic = magic;
    sh->flags = flags;
    sh->length = length;
    sh->offset = offset;
    sh->bufval = JS_DupValue(ctx, argv[buf_arg]);
    sh->resolve = JS_NULL;
    sh->reject = JS_NULL;
    if (magic == MAGIC_SOCKET_SENDTO) {
        if (JS_ToSockaddrStruct(ctx, argv[1], &sh->sockaddr, (intptr_t)sockfd))
            goto fail;
    }
    promise = JS_NewPromiseCapability(ctx, resolving_funcs);
    if (JS_IsException(promise))
        goto fail;
    sh->resolve = JS_DupValue(ctx, resolving_funcs[0]);
    sh->reject = JS_DupValue(ctx, resolving_funcs[1]);
    JS_FreeValue(ctx, resolving_funcs[0]);
    JS_FreeValue(ctx, resolving_funcs[1]);
    list_add_tail(&sh->link, &ts->os_sock_handlers);
    return promise;
fail:
    JS_FreeValue(ctx, sh->bufval);
    JS_FreeValue(ctx, sh->resolve);
    JS_FreeValue(ctx, sh->reject);
    JS_FreeValue(ctx, resolving_funcs[0]);
    JS_FreeValue(ctx, resolving_funcs[1]);
    js_free_rt(rt, sh);
    return JS_EXCEPTION;
}

static JSValue js_os_accept(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    return js_os_connect_accept(ctx, this_val, argc, argv, MAGIC_SOCKET_ACCEPT);
}

static JSValue js_os_connect(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    return js_os_connect_accept(ctx, this_val, argc, argv, MAGIC_SOCKET_CONNECT);
}

static JSValue js_os_recv(JSContext *ctx, JSValueConst this_val,
                          int argc, JSValueConst *argv)
{
    return js_os_recv_send(ctx, this_val, argc, argv, MAGIC_SOCKET_RECV);
}

static JSValue js_os_send(JSContext *ctx, JSValueConst this_val,
                          int argc, JSValueConst *argv)
{
    return js_os_recv_send(ctx, this_val, argc, argv, MAGIC_SOCKET_SEND);
}

static JSValue js_os_recvfrom(JSContext *ctx, JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    return js_os_recv_send(ctx, this_val, argc, argv, MAGIC_SOCKET_RECVFROM);
}

static JSValue js_os_sendto(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    return js_os_recv_send(ctx, this_val, argc, argv, MAGIC_SOCKET_SENDTO);
}

/* parse getaddrinfo hints (flags/family/socktype/service) into a C addrinfo */
static int js_parse_addrinfo_hints(JSContext *ctx, JSValueConst obj,
                                   struct addrinfo *hints, const char **service)
{
    JSValue val;
    memset(hints, 0, sizeof(*hints));
    *service = NULL;
    if (!JS_IsObject(obj))
        return 0;
    val = JS_GetPropertyStr(ctx, obj, "flags");
    if (!JS_IsUndefined(val)) {
        uint32_t flags;
        if (JS_ToUint32(ctx, &flags, val)) {
            JS_FreeValue(ctx, val);
            return -1;
        }
        hints->ai_flags = flags;
    }
    JS_FreeValue(ctx, val);
    val = JS_GetPropertyStr(ctx, obj, "family");
    if (!JS_IsUndefined(val) && JS_ToInt32(ctx, &hints->ai_family, val)) {
        JS_FreeValue(ctx, val);
        return -1;
    }
    JS_FreeValue(ctx, val);
    val = JS_GetPropertyStr(ctx, obj, "socktype");
    if (!JS_IsUndefined(val) && JS_ToInt32(ctx, &hints->ai_socktype, val)) {
        JS_FreeValue(ctx, val);
        return -1;
    }
    JS_FreeValue(ctx, val);
    val = JS_GetPropertyStr(ctx, obj, "service");
    if (!JS_IsUndefined(val)) {
        *service = JS_ToCString(ctx, val);
        if (!*service) {
            JS_FreeValue(ctx, val);
            return -1;
        }
    }
    JS_FreeValue(ctx, val);
    return 0;
}

static JSValue js_os_getaddrinfo(JSContext *ctx, JSValueConst this_val,
                                 int argc, JSValueConst *argv)
{
    const char *node = NULL, *service = NULL;
    struct addrinfo hints, *ai = NULL;
    int ret;
    JSValue arr;

    if (!JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
        node = JS_ToCString(ctx, argv[0]);
        if (!node)
            return JS_EXCEPTION;
    }
    memset(&hints, 0, sizeof(hints));
    if (argc > 1 && js_parse_addrinfo_hints(ctx, argv[1], &hints, &service))
        goto fail;
    ret = getaddrinfo(node, service, &hints, &ai);
    if (ret != 0) {
        arr = JS_NewInt32(ctx, js_eai_norm(ret));
    } else {
        arr = js_build_addrinfo_array(ctx, ai, hints.ai_flags);
    }
    /* free the whole chain via the head pointer on both paths */
    if (ai)
        freeaddrinfo(ai);
    if (node)
        JS_FreeCString(ctx, node);
    if (service)
        JS_FreeCString(ctx, service);
    return arr;
fail:
    if (node)
        JS_FreeCString(ctx, node);
    if (service)
        JS_FreeCString(ctx, service);
    return JS_EXCEPTION;
}

static JSValue js_os_getaddrinfoAsync(JSContext *ctx, JSValueConst this_val,
                                      int argc, JSValueConst *argv)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSResolverRequest *req;
    JSValue promise;

    req = js_mallocz(ctx, sizeof(*req));
    if (!req)
        return JS_EXCEPTION;
    req->resolve = JS_NULL;
    req->reject = JS_NULL;
    req->type = 0;
    if (!JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
        const char *node = JS_ToCString(ctx, argv[0]);
        if (!node)
            goto fail;
        req->node = strdup(node);
        JS_FreeCString(ctx, node);
        if (!req->node)
            goto fail;
    }
    if (argc > 1) {
        const char *service = NULL;
        if (js_parse_addrinfo_hints(ctx, argv[1], &req->hints, &service))
            goto fail;
        if (service) {
            req->service = strdup(service);
            JS_FreeCString(ctx, service);
            if (!req->service)
                goto fail;
        }
    }
    promise = js_resolver_submit(ctx, req);
    if (JS_IsException(promise))
        goto fail;
    return promise;
fail:
    js_resolver_request_free(rt, req);
    return JS_EXCEPTION;
}

static JSValue js_os_getnameinfo(JSContext *ctx, JSValueConst this_val,
                                 int argc, JSValueConst *argv)
{
    struct sockaddr_storage addr;
    char host[NI_MAXHOST], serv[NI_MAXSERV];
    int flags = 0, ret;
    JSValue obj;

    if (JS_ToSockaddrStruct(ctx, argv[0], &addr, -1))
        return JS_EXCEPTION;
    if (argc > 1 && !JS_IsUndefined(argv[1]) && JS_ToInt32(ctx, &flags, argv[1]))
        return JS_EXCEPTION;
    ret = getnameinfo((struct sockaddr *)&addr, js_sockaddr_len(&addr),
                      host, sizeof(host), serv, sizeof(serv), flags);
    if (ret != 0)
        return JS_NewInt32(ctx, js_eai_norm(ret));
    obj = JS_NewObject(ctx);
    if (JS_IsException(obj))
        return obj;
    JS_DefinePropertyValueStr(ctx, obj, "host", JS_NewString(ctx, host), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, obj, "service", JS_NewString(ctx, serv), JS_PROP_C_W_E);
    return obj;
}

static JSValue js_os_getnameinfoAsync(JSContext *ctx, JSValueConst this_val,
                                      int argc, JSValueConst *argv)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSResolverRequest *req;
    JSValue promise;

    req = js_mallocz(ctx, sizeof(*req));
    if (!req)
        return JS_EXCEPTION;
    req->resolve = JS_NULL;
    req->reject = JS_NULL;
    req->type = 1;
    if (JS_ToSockaddrStruct(ctx, argv[0], &req->sockaddr, -1))
        goto fail;
    if (argc > 1 && !JS_IsUndefined(argv[1]) && JS_ToInt32(ctx, &req->ni_flags, argv[1]))
        goto fail;
    promise = js_resolver_submit(ctx, req);
    if (JS_IsException(promise))
        goto fail;
    return promise;
fail:
    js_resolver_request_free(rt, req);
    return JS_EXCEPTION;
}

static JSValue js_os_gethostname(JSContext *ctx, JSValueConst this_val,
                                 int argc, JSValueConst *argv)
{
    char buf[256];
    ssize_t err = js_get_sockerrno(gethostname(buf, sizeof(buf)));
    if (err < 0)
        return JS_NewInt64(ctx, err);
    buf[sizeof(buf) - 1] = '\0';
    return JS_NewString(ctx, buf);
}

static JSValue js_os_inet_ntop(JSContext *ctx, JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    int family;
    size_t size;
    uint8_t *buf;
    char str[INET6_ADDRSTRLEN];
    const char *res;

    if (JS_ToInt32(ctx, &family, argv[0]))
        return JS_EXCEPTION;
    buf = JS_GetArrayBuffer(ctx, &size, argv[1]);
    if (!buf)
        return JS_EXCEPTION;
    if ((family == AF_INET && size < 4) || (family == AF_INET6 && size < 16))
        return JS_ThrowRangeError(ctx, "address buffer too small");
    res = inet_ntop(family, buf, str, sizeof(str));
    if (!res)
        return JS_NewInt64(ctx, js_get_sockerrno(-1));
    return JS_NewString(ctx, str);
}

static JSValue js_os_inet_pton(JSContext *ctx, JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    int family, ret;
    const char *str;
    uint8_t addr[16];
    size_t len;

    if (JS_ToInt32(ctx, &family, argv[0]))
        return JS_EXCEPTION;
    str = JS_ToCString(ctx, argv[1]);
    if (!str)
        return JS_EXCEPTION;
    if (family != AF_INET && family != AF_INET6) {
        JS_FreeCString(ctx, str);
        return JS_ThrowTypeError(ctx, "invalid address family");
    }
    len = family == AF_INET ? 4 : 16;
    ret = inet_pton(family, str, addr);
    JS_FreeCString(ctx, str);
    if (ret != 1)
        return JS_NewInt32(ctx, ret == 0 ? -EINVAL : (int)js_get_sockerrno(-1));
    return JS_NewArrayBufferCopy(ctx, addr, len);
}

static JSValue js_os_socketpair(JSContext *ctx, JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    /* AF_UNIX may be missing from older Windows SDKs; it is only the POSIX
       default as the Windows loopback pair ignores this argument */
#ifdef AF_UNIX
    int domain = AF_UNIX;
#else
    int domain = AF_INET;
#endif
    int type = SOCK_STREAM;
    intptr_t fds[2];
    JSValue arr;

    if (argc > 0 && !JS_IsUndefined(argv[0]) && JS_ToInt32(ctx, &domain, argv[0]))
        return JS_EXCEPTION;
    if (argc > 1 && !JS_IsUndefined(argv[1]) && JS_ToInt32(ctx, &type, argv[1]))
        return JS_EXCEPTION;
#if defined(_WIN32)
    {
        SOCKET pair[2];
        if (js_win_loopback_pair(pair))
            return JS_NewInt64(ctx, -WSAGetLastError());
        fds[0] = (intptr_t)pair[0];
        fds[1] = (intptr_t)pair[1];
    }
#else
    {
        int pfds[2], i;
        ssize_t err = js_get_sockerrno(socketpair(domain, type, 0, pfds));
        if (err < 0)
            return JS_NewInt64(ctx, err);
        for (i = 0; i < 2; i++) {
            err = js_sock_setup(pfds[i]);
            if (err < 0) {
                js_sock_close(pfds[0]);
                js_sock_close(pfds[1]);
                return JS_NewInt64(ctx, err);
            }
        }
        fds[0] = pfds[0];
        fds[1] = pfds[1];
    }
#endif
    if (js_os_sock_register(rt, fds[0]) < 0) {
        js_sock_close(fds[0]);
        js_sock_close(fds[1]);
        return JS_NewInt64(ctx, -ENOMEM);
    }
    if (js_os_sock_register(rt, fds[1]) < 0) {
        js_os_sock_unregister(rt, fds[0]);
        js_sock_close(fds[0]);
        js_sock_close(fds[1]);
        return JS_NewInt64(ctx, -ENOMEM);
    }
    arr = JS_NewArray(ctx);
    if (JS_IsException(arr)) {
        /* out of memory: unregister and close the pair before bailing out */
        js_os_sock_unregister(rt, fds[0]);
        js_os_sock_unregister(rt, fds[1]);
        js_sock_close(fds[0]);
        js_sock_close(fds[1]);
        return arr;
    }
    JS_DefinePropertyValueUint32(ctx, arr, 0, JS_NewInt64(ctx, fds[0]), JS_PROP_C_W_E);
    JS_DefinePropertyValueUint32(ctx, arr, 1, JS_NewInt64(ctx, fds[1]), JS_PROP_C_W_E);
    return arr;
}
#endif /* USE_NETWORK */

#define OS_FLAG(x) JS_PROP_INT32_DEF(#x, x, JS_PROP_CONFIGURABLE )
/* EAI_* export as positive magnitudes (errors are returned negative) */
#define OS_EAI(x) JS_PROP_INT32_DEF(#x, ((x) < 0 ? -(x) : (x)), JS_PROP_CONFIGURABLE )

static const JSCFunctionListEntry js_os_funcs[] = {
    JS_CFUNC_DEF("open", 2, js_os_open ),
    OS_FLAG(O_RDONLY),
    OS_FLAG(O_WRONLY),
    OS_FLAG(O_RDWR),
    OS_FLAG(O_APPEND),
    OS_FLAG(O_CREAT),
    OS_FLAG(O_EXCL),
    OS_FLAG(O_TRUNC),
#if defined(_WIN32)
    OS_FLAG(O_BINARY),
    OS_FLAG(O_TEXT),
#endif
    JS_CFUNC_DEF("close", 1, js_os_close ),
    JS_CFUNC_DEF("seek", 3, js_os_seek ),
    JS_CFUNC_MAGIC_DEF("read", 4, js_os_read_write, 0 ),
    JS_CFUNC_MAGIC_DEF("write", 4, js_os_read_write, 1 ),
    JS_CFUNC_DEF("isatty", 1, js_os_isatty ),
    JS_CFUNC_DEF("ttyGetWinSize", 1, js_os_ttyGetWinSize ),
    JS_CFUNC_DEF("ttySetRaw", 1, js_os_ttySetRaw ),
    JS_CFUNC_DEF("remove", 1, js_os_remove ),
    JS_CFUNC_DEF("rename", 2, js_os_rename ),
    JS_CFUNC_MAGIC_DEF("setReadHandler", 2, js_os_setReadHandler, 0 ),
    JS_CFUNC_MAGIC_DEF("setWriteHandler", 2, js_os_setReadHandler, 1 ),
    JS_CFUNC_DEF("signal", 2, js_os_signal ),
    OS_FLAG(SIGINT),
    OS_FLAG(SIGABRT),
    OS_FLAG(SIGFPE),
    OS_FLAG(SIGILL),
    OS_FLAG(SIGSEGV),
    OS_FLAG(SIGTERM),
#if !defined(_WIN32)
    OS_FLAG(SIGQUIT),
    OS_FLAG(SIGPIPE),
    OS_FLAG(SIGALRM),
    OS_FLAG(SIGUSR1),
    OS_FLAG(SIGUSR2),
    OS_FLAG(SIGCHLD),
    OS_FLAG(SIGCONT),
    OS_FLAG(SIGSTOP),
    OS_FLAG(SIGTSTP),
    OS_FLAG(SIGTTIN),
    OS_FLAG(SIGTTOU),
#endif
    JS_CFUNC_DEF("now", 0, js_os_now ),
    JS_CFUNC_DEF("setTimeout", 2, js_os_setTimeout ),
    JS_CFUNC_DEF("clearTimeout", 1, js_os_clearTimeout ),
    JS_CFUNC_DEF("sleepAsync", 1, js_os_sleepAsync ),
    JS_PROP_STRING_DEF("platform", OS_PLATFORM, 0 ),
    JS_CFUNC_DEF("getcwd", 0, js_os_getcwd ),
    JS_CFUNC_DEF("chdir", 1, js_os_chdir ),
    JS_CFUNC_DEF("mkdir", 1, js_os_mkdir ),
    JS_CFUNC_DEF("readdir", 1, js_os_readdir ),
    /* st_mode constants */
    OS_FLAG(S_IFMT),
    OS_FLAG(S_IFIFO),
    OS_FLAG(S_IFCHR),
    OS_FLAG(S_IFDIR),
    OS_FLAG(S_IFBLK),
    OS_FLAG(S_IFREG),
#if !defined(_WIN32)
    OS_FLAG(S_IFSOCK),
    OS_FLAG(S_IFLNK),
    OS_FLAG(S_ISGID),
    OS_FLAG(S_ISUID),
#endif
    JS_CFUNC_MAGIC_DEF("stat", 1, js_os_stat, 0 ),
    JS_CFUNC_DEF("utimes", 3, js_os_utimes ),
    JS_CFUNC_DEF("sleep", 1, js_os_sleep ),
    JS_CFUNC_DEF("realpath", 1, js_os_realpath ),
#if !defined(_WIN32)
    JS_CFUNC_MAGIC_DEF("lstat", 1, js_os_stat, 1 ),
    JS_CFUNC_DEF("symlink", 2, js_os_symlink ),
    JS_CFUNC_DEF("readlink", 1, js_os_readlink ),
    JS_CFUNC_DEF("exec", 1, js_os_exec ),
    JS_CFUNC_DEF("getpid", 0, js_os_getpid ),
    JS_CFUNC_DEF("waitpid", 2, js_os_waitpid ),
    OS_FLAG(WNOHANG),
    JS_CFUNC_DEF("pipe", 0, js_os_pipe ),
    JS_CFUNC_DEF("kill", 2, js_os_kill ),
    JS_CFUNC_DEF("dup", 1, js_os_dup ),
    JS_CFUNC_DEF("dup2", 2, js_os_dup2 ),
#endif
#if USE_NETWORK
    /* socket API */
    JS_CFUNC_DEF("socket", 3, js_os_socket ),
    JS_CFUNC_DEF("bind", 2, js_os_bind ),
    JS_CFUNC_DEF("listen", 2, js_os_listen ),
    JS_CFUNC_DEF("accept", 1, js_os_accept ),
    JS_CFUNC_DEF("connect", 2, js_os_connect ),
    JS_CFUNC_DEF("recv", 5, js_os_recv ),
    JS_CFUNC_DEF("send", 5, js_os_send ),
    JS_CFUNC_DEF("recvfrom", 5, js_os_recvfrom ),
    JS_CFUNC_DEF("sendto", 6, js_os_sendto ),
    JS_CFUNC_DEF("shutdown", 2, js_os_shutdown ),
    JS_CFUNC_MAGIC_DEF("getsockopt", 4, js_os_get_setsockopt, 0 ),
    JS_CFUNC_MAGIC_DEF("setsockopt", 4, js_os_get_setsockopt, 1 ),
    JS_CFUNC_MAGIC_DEF("getsockname", 1, js_os_getname, 0 ),
    JS_CFUNC_MAGIC_DEF("getpeername", 1, js_os_getname, 1 ),
    JS_CFUNC_DEF("getaddrinfo", 2, js_os_getaddrinfo ),
    JS_CFUNC_DEF("getaddrinfoAsync", 2, js_os_getaddrinfoAsync ),
    JS_CFUNC_DEF("getnameinfo", 2, js_os_getnameinfo ),
    JS_CFUNC_DEF("getnameinfoAsync", 2, js_os_getnameinfoAsync ),
    JS_CFUNC_DEF("gethostname", 0, js_os_gethostname ),
    JS_CFUNC_DEF("inet_ntop", 2, js_os_inet_ntop ),
    JS_CFUNC_DEF("inet_pton", 2, js_os_inet_pton ),
    JS_CFUNC_DEF("socketpair", 2, js_os_socketpair ),
    OS_FLAG(AF_INET),
    OS_FLAG(AF_INET6),
#ifdef AF_UNIX
    OS_FLAG(AF_UNIX),
#endif
    OS_FLAG(SOCK_STREAM),
    OS_FLAG(SOCK_DGRAM),
    OS_FLAG(SOCK_RAW),
    OS_FLAG(SOL_SOCKET),
    OS_FLAG(SO_REUSEADDR),
    OS_FLAG(SO_RCVBUF),
    OS_FLAG(SO_SNDBUF),
    OS_FLAG(SO_ERROR),
    OS_FLAG(SO_KEEPALIVE),
    OS_FLAG(SO_BROADCAST),
    OS_FLAG(IPPROTO_IP),
    OS_FLAG(IPPROTO_TCP),
    OS_FLAG(IPPROTO_UDP),
    OS_FLAG(IPPROTO_IPV6),
    OS_FLAG(TCP_NODELAY),
#if defined(_WIN32)
    JS_PROP_INT32_DEF("SHUT_RD", SD_RECEIVE, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("SHUT_WR", SD_SEND, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("SHUT_RDWR", SD_BOTH, JS_PROP_CONFIGURABLE),
#else
    OS_FLAG(SHUT_RD),
    OS_FLAG(SHUT_WR),
    OS_FLAG(SHUT_RDWR),
#endif
    /* multicast */
    OS_FLAG(IP_ADD_MEMBERSHIP),
    OS_FLAG(IP_DROP_MEMBERSHIP),
    OS_FLAG(IP_MULTICAST_IF),
    OS_FLAG(IP_MULTICAST_TTL),
    OS_FLAG(IP_MULTICAST_LOOP),
    OS_FLAG(IPV6_JOIN_GROUP),
    OS_FLAG(IPV6_LEAVE_GROUP),
    OS_FLAG(IPV6_MULTICAST_IF),
    OS_FLAG(IPV6_MULTICAST_HOPS),
    OS_FLAG(IPV6_MULTICAST_LOOP),
    /* sockopt extensions */
    OS_FLAG(IPV6_V6ONLY),
    OS_FLAG(SO_LINGER),
    OS_FLAG(SO_RCVTIMEO),
    OS_FLAG(SO_SNDTIMEO),
    OS_FLAG(SO_ACCEPTCONN),
    OS_FLAG(SO_TYPE),
    OS_FLAG(IP_TTL),
    OS_FLAG(IP_TOS),
#ifdef SO_REUSEPORT
    OS_FLAG(SO_REUSEPORT),
#endif
#ifdef SO_PROTOCOL
    OS_FLAG(SO_PROTOCOL),
#endif
#ifdef SO_DOMAIN
    OS_FLAG(SO_DOMAIN),
#endif
#ifdef TCP_KEEPIDLE
    OS_FLAG(TCP_KEEPIDLE),
#endif
#ifdef TCP_KEEPINTVL
    OS_FLAG(TCP_KEEPINTVL),
#endif
#ifdef TCP_KEEPCNT
    OS_FLAG(TCP_KEEPCNT),
#endif
    /* MSG_* flags */
    OS_FLAG(MSG_PEEK),
    OS_FLAG(MSG_OOB),
    OS_FLAG(MSG_WAITALL),
#ifdef MSG_DONTWAIT
    OS_FLAG(MSG_DONTWAIT),
#endif
#ifdef MSG_TRUNC
    OS_FLAG(MSG_TRUNC),
#endif
#ifdef MSG_NOSIGNAL
    OS_FLAG(MSG_NOSIGNAL),
#endif
    /* AI_* hints flags */
    OS_FLAG(AI_PASSIVE),
    OS_FLAG(AI_CANONNAME),
    OS_FLAG(AI_NUMERICHOST),
    OS_FLAG(AI_NUMERICSERV),
    OS_FLAG(AI_V4MAPPED),
    OS_FLAG(AI_ALL),
    OS_FLAG(AI_ADDRCONFIG),
    /* NI_* flags */
    OS_FLAG(NI_NUMERICHOST),
    OS_FLAG(NI_NUMERICSERV),
    OS_FLAG(NI_NOFQDN),
    OS_FLAG(NI_NAMEREQD),
    OS_FLAG(NI_DGRAM),
    /* EAI_* error codes */
    OS_EAI(EAI_AGAIN),
    OS_EAI(EAI_BADFLAGS),
    OS_EAI(EAI_FAIL),
    OS_EAI(EAI_FAMILY),
    OS_EAI(EAI_MEMORY),
    OS_EAI(EAI_NONAME),
    OS_EAI(EAI_SERVICE),
    OS_EAI(EAI_SOCKTYPE),
#ifdef EAI_SYSTEM
    OS_EAI(EAI_SYSTEM),
#endif
#ifdef EAI_OVERFLOW
    OS_EAI(EAI_OVERFLOW),
#endif
#endif /* USE_NETWORK */
};

static int js_os_init(JSContext *ctx, JSModuleDef *m)
{
    os_poll_func = js_os_poll;

#ifdef USE_WORKER
    {
        JSRuntime *rt = JS_GetRuntime(ctx);
        JSThreadState *ts = JS_GetRuntimeOpaque(rt);
        JSValue proto, obj;
        /* Worker class */
        JS_NewClassID(&js_worker_class_id);
        JS_NewClass(JS_GetRuntime(ctx), js_worker_class_id, &js_worker_class);
        proto = JS_NewObject(ctx);
        JS_SetPropertyFunctionList(ctx, proto, js_worker_proto_funcs, countof(js_worker_proto_funcs));

        obj = JS_NewCFunction2(ctx, js_worker_ctor, "Worker", 1,
                               JS_CFUNC_constructor, 0);
        JS_SetConstructor(ctx, obj, proto);

        JS_SetClassProto(ctx, js_worker_class_id, proto);

        /* set 'Worker.parent' if necessary */
        if (ts->recv_pipe && ts->send_pipe) {
            JS_DefinePropertyValueStr(ctx, obj, "parent",
                                      js_worker_ctor_internal(ctx, JS_UNDEFINED, ts->recv_pipe, ts->send_pipe),
                                      JS_PROP_C_W_E);
        }

        JS_SetModuleExport(ctx, m, "Worker", obj);
    }
#endif /* USE_WORKER */

    return JS_SetModuleExportList(ctx, m, js_os_funcs,
                                  countof(js_os_funcs));
}

JSModuleDef *js_init_module_os(JSContext *ctx, const char *module_name)
{
    JSModuleDef *m;
    m = JS_NewCModule(ctx, module_name, js_os_init);
    if (!m)
        return NULL;
    JS_AddModuleExportList(ctx, m, js_os_funcs, countof(js_os_funcs));
#ifdef USE_WORKER
    JS_AddModuleExport(ctx, m, "Worker");
#endif
    return m;
}

/**********************************************************/

static JSValue js_print(JSContext *ctx, JSValueConst this_val,
                        int argc, JSValueConst *argv)
{
    int i;
    JSValueConst v;
    
    for(i = 0; i < argc; i++) {
        if (i != 0)
            putchar(' ');
        v = argv[i];
        if (JS_IsString(v)) {
            const char *str;
            size_t len;
            str = JS_ToCStringLen(ctx, &len, v);
            if (!str)
                return JS_EXCEPTION;
            fwrite(str, 1, len, stdout);
            JS_FreeCString(ctx, str);
        } else {
            JS_PrintValue(ctx, js_print_value_write, stdout, v, NULL);
        }
    }
    putchar('\n');
    return JS_UNDEFINED;
}

static JSValue js_console_log(JSContext *ctx, JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    JSValue ret;
    ret = js_print(ctx, this_val, argc, argv);
    fflush(stdout);
    return ret;
}

void js_std_add_helpers(JSContext *ctx, int argc, char **argv)
{
    JSValue global_obj, console, args, performance;
    int i;

    /* XXX: should these global definitions be enumerable? */
    global_obj = JS_GetGlobalObject(ctx);

    console = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, console, "log",
                      JS_NewCFunction(ctx, js_console_log, "log", 1));
    JS_SetPropertyStr(ctx, global_obj, "console", console);

    performance = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, performance, "now",
                      JS_NewCFunction(ctx, js_os_now, "now", 0));
    JS_SetPropertyStr(ctx, global_obj, "performance", performance);

    /* same methods as the mozilla JS shell */
    if (argc >= 0) {
        args = JS_NewArray(ctx);
        for(i = 0; i < argc; i++) {
            JS_SetPropertyUint32(ctx, args, i, JS_NewString(ctx, argv[i]));
        }
        JS_SetPropertyStr(ctx, global_obj, "scriptArgs", args);
    }

    JS_SetPropertyStr(ctx, global_obj, "print",
                      JS_NewCFunction(ctx, js_print, "print", 1));
    JS_SetPropertyStr(ctx, global_obj, "__loadScript",
                      JS_NewCFunction(ctx, js_loadScript, "__loadScript", 1));

    JS_FreeValue(ctx, global_obj);
}

static void js_std_atomics_waker(JSRuntime *rt, void *opaque)
{
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    if (ts) {
        js_waker_signal(&ts->atomics_async_waker);
    }
}

void js_std_init_handlers(JSRuntime *rt)
{
    JSThreadState *ts;

    ts = malloc(sizeof(*ts));
    if (!ts) {
        fprintf(stderr, "Could not allocate memory for the worker");
        exit(1);
    }
    memset(ts, 0, sizeof(*ts));
#if defined(_WIN32)
    /* Winsock must be up before any waker (loopback socketpair) is created */
    {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            fprintf(stderr, "Could not initialize Winsock\n");
            free(ts);
            exit(1);
        }
    }
#endif
    init_list_head(&ts->os_rw_handlers);
#if USE_NETWORK
    init_list_head(&ts->os_sock_handlers);
    init_list_head(&ts->os_sock_handles);
#endif
    init_list_head(&ts->os_signal_handlers);
    init_list_head(&ts->os_timers);
    init_list_head(&ts->port_list);
    init_list_head(&ts->rejected_promise_list);
    ts->next_timer_id = 1;

#if USE_NETWORK
    /* async DNS resolver: its thread and waker are created on first request */
    init_list_head(&ts->resolver.pending);
    init_list_head(&ts->resolver.done);
    ts->resolver.started = FALSE;
    ts->resolver.outstanding = 0;
#endif

    if (js_waker_init(&ts->atomics_async_waker)) {
        fprintf(stderr, "Could not create atomics_async_waker\n");
        exit(1);
    }
    /* Note: could be done once */
    JS_AtomicsSetAsyncWaker(js_std_atomics_waker, NULL);
    
    JS_SetRuntimeOpaque(rt, ts);

#ifdef USE_WORKER
    /* set the SharedArrayBuffer memory handlers */
    {
        JSSharedArrayBufferFunctions sf;
        memset(&sf, 0, sizeof(sf));
        sf.sab_alloc = js_sab_alloc;
        sf.sab_free = js_sab_free;
        sf.sab_dup = js_sab_dup;
        JS_SetSharedArrayBufferFunctions(rt, &sf);
    }
#endif
}

void js_std_free_handlers(JSRuntime *rt)
{
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    struct list_head *el, *el1;

    list_for_each_safe(el, el1, &ts->os_rw_handlers) {
        JSOSRWHandler *rh = list_entry(el, JSOSRWHandler, link);
        free_rw_handler(rt, rh);
    }

#if USE_NETWORK
    /* discard pending socket operations; the runtime is going away */
    list_for_each_safe(el, el1, &ts->os_sock_handlers) {
        JSOSSockHandler *sh = list_entry(el, JSOSSockHandler, link);
        free_sock_handler(rt, sh);
    }

    /* close every socket owned by this runtime */
    list_for_each_safe(el, el1, &ts->os_sock_handles) {
        JSOSockHandle *h = list_entry(el, JSOSockHandle, link);
        js_sock_close(h->handle);
        list_del(&h->link);
        js_free_rt(rt, h);
    }
#endif

    list_for_each_safe(el, el1, &ts->os_signal_handlers) {
        JSOSSignalHandler *sh = list_entry(el, JSOSSignalHandler, link);
        free_sh(rt, sh);
    }

    list_for_each_safe(el, el1, &ts->os_timers) {
        JSOSTimer *th = list_entry(el, JSOSTimer, link);
        free_timer(rt, th);
    }

    list_for_each_safe(el, el1, &ts->rejected_promise_list) {
        JSRejectedPromiseEntry *rp = list_entry(el, JSRejectedPromiseEntry, link);
        JS_FreeValueRT(rt, rp->promise);
        JS_FreeValueRT(rt, rp->reason);
        free(rp);
    }

#if defined(_WIN32)
    js_stdin_stop(ts);
#endif
#if USE_NETWORK
    js_resolver_stop(rt);
#endif

#ifdef USE_WORKER
    js_free_message_pipe(ts->recv_pipe);
    js_free_message_pipe(ts->send_pipe);

    list_for_each_safe(el, el1, &ts->port_list) {
        JSWorkerMessageHandler *port = list_entry(el, JSWorkerMessageHandler, link);
        /* unlink the message ports. They are freed by the Worker object */
        port->link.prev = NULL;
        port->link.next = NULL;
    }
#endif

    js_waker_close(&ts->atomics_async_waker);
    
#if defined(_WIN32)
    WSACleanup();
#endif

    free(ts->poll_fds);

    free(ts);
    JS_SetRuntimeOpaque(rt, NULL); /* fail safe */
}

static void js_std_dump_error1(JSContext *ctx, JSValueConst exception_val)
{
    JS_PrintValue(ctx, js_print_value_write, stderr, exception_val, NULL);
    fputc('\n', stderr);
}

void js_std_dump_error(JSContext *ctx)
{
    JSValue exception_val;

    exception_val = JS_GetException(ctx);
    js_std_dump_error1(ctx, exception_val);
    JS_FreeValue(ctx, exception_val);
}

static JSRejectedPromiseEntry *find_rejected_promise(JSContext *ctx, JSThreadState *ts,
                                                     JSValueConst promise)
{
    struct list_head *el;

    list_for_each(el, &ts->rejected_promise_list) {
        JSRejectedPromiseEntry *rp = list_entry(el, JSRejectedPromiseEntry, link);
        if (JS_SameValue(ctx, rp->promise, promise))
            return rp;
    }
    return NULL;
}

void js_std_promise_rejection_tracker(JSContext *ctx, JSValueConst promise,
                                      JSValueConst reason,
                                      BOOL is_handled, void *opaque)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    JSRejectedPromiseEntry *rp;

    if (!is_handled) {
        /* add a new entry if needed */
        rp = find_rejected_promise(ctx, ts, promise);
        if (!rp) {
            rp = malloc(sizeof(*rp));
            if (rp) {
                rp->promise = JS_DupValue(ctx, promise);
                rp->reason = JS_DupValue(ctx, reason);
                list_add_tail(&rp->link, &ts->rejected_promise_list);
            }
        }
    } else {
        /* the rejection is handled, so the entry can be removed if present */
        rp = find_rejected_promise(ctx, ts, promise);
        if (rp) {
            JS_FreeValue(ctx, rp->promise);
            JS_FreeValue(ctx, rp->reason);
            list_del(&rp->link);
            free(rp);
        }
    }
}

/* check if there are pending promise rejections. It must be done
   asynchrously in case a rejected promise is handled later. Currently
   we do it once the application is about to sleep. It could be done
   more often if needed. */
static void js_std_promise_rejection_check(JSContext *ctx)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSThreadState *ts = JS_GetRuntimeOpaque(rt);
    struct list_head *el;

    if (unlikely(!list_empty(&ts->rejected_promise_list))) {
        list_for_each(el, &ts->rejected_promise_list) {
            JSRejectedPromiseEntry *rp = list_entry(el, JSRejectedPromiseEntry, link);
            fprintf(stderr, "Possibly unhandled promise rejection: ");
            js_std_dump_error1(ctx, rp->reason);
        }
        exit(1);
    }
}

/* main loop which calls the user JS callbacks */
void js_std_loop(JSContext *ctx)
{
    int err;

    for(;;) {
        /* execute the pending jobs */
        for(;;) {
            err = JS_ExecutePendingJob(JS_GetRuntime(ctx), NULL);
            if (err <= 0) {
                if (err < 0)
                    js_std_dump_error(ctx);
                break;
            }
        }

        js_std_promise_rejection_check(ctx);
        
        if (!os_poll_func || os_poll_func(ctx))
            break;
    }
}

/* Wait for a promise and execute pending jobs while waiting for
   it. Return the promise result or JS_EXCEPTION in case of promise
   rejection. */
JSValue js_std_await(JSContext *ctx, JSValue obj)
{
    JSValue ret;
    int state;

    for(;;) {
        state = JS_PromiseState(ctx, obj);
        if (state == JS_PROMISE_FULFILLED) {
            ret = JS_PromiseResult(ctx, obj);
            JS_FreeValue(ctx, obj);
            break;
        } else if (state == JS_PROMISE_REJECTED) {
            ret = JS_Throw(ctx, JS_PromiseResult(ctx, obj));
            JS_FreeValue(ctx, obj);
            break;
        } else if (state == JS_PROMISE_PENDING) {
            int err;
            err = JS_ExecutePendingJob(JS_GetRuntime(ctx), NULL);
            if (err < 0) {
                js_std_dump_error(ctx);
            }
            if (err == 0) {
                js_std_promise_rejection_check(ctx);

                if (os_poll_func)
                    os_poll_func(ctx);
            }
        } else {
            /* not a promise */
            ret = obj;
            break;
        }
    }
    return ret;
}

void js_std_eval_binary(JSContext *ctx, const uint8_t *buf, size_t buf_len,
                        int load_only)
{
    JSValue obj, val;
    obj = JS_ReadObject(ctx, buf, buf_len, JS_READ_OBJ_BYTECODE);
    if (JS_IsException(obj))
        goto exception;
    if (load_only) {
        if (JS_VALUE_GET_TAG(obj) == JS_TAG_MODULE) {
            js_module_set_import_meta(ctx, obj, FALSE, FALSE);
        }
        JS_FreeValue(ctx, obj);
    } else {
        if (JS_VALUE_GET_TAG(obj) == JS_TAG_MODULE) {
            if (JS_ResolveModule(ctx, obj) < 0) {
                JS_FreeValue(ctx, obj);
                goto exception;
            }
            js_module_set_import_meta(ctx, obj, FALSE, TRUE);
            val = JS_EvalFunction(ctx, obj);
            val = js_std_await(ctx, val);
        } else {
            val = JS_EvalFunction(ctx, obj);
        }
        if (JS_IsException(val)) {
        exception:
            js_std_dump_error(ctx);
            exit(1);
        }
        JS_FreeValue(ctx, val);
    }
}

void js_std_eval_binary_data_module(JSContext *ctx,
                                    const uint8_t *buf, size_t buf_len,
                                    const char *module_name)
{
    JSValue obj;
    JSModuleDef *m;
    
    obj = JS_ReadObject(ctx, buf, buf_len, 0);
    if (JS_IsException(obj))
        goto exception;
    m = create_data_module(ctx, module_name, obj);
    if (!m) {
    exception:
        js_std_dump_error(ctx);
        exit(1);
    }
}

