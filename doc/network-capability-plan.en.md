# Network Capability Plan(To be consistent with the Chinese version)

> Refactor the full network capability on top of master, based on the pr-405 interface. This document focuses on the **current state** and the **target design**.
> Principles: unified across both platforms, handle safety, complete capability, non-blocking DNS, every behavior explicitly specified.

---

## 1. Goals & Scope

Build a complete asynchronous socket network capability on master's (quickjs-ng style, VERSION `2026-06-04`) libc event-loop framework. The interface is taken from pr-405 and extended to a complete set.

**Deliverables**:
- Complete socket API (TCP/UDP, sync/async, DNS sync/async, sockopt, multicast, socketpair, inet conversion).
- Unified readiness layer across both platforms (POSIX `poll()` / Win `WSAPoll`).
- intptr_t handles + per-runtime registry.
- Non-blocking DNS resolver thread.
- `USE_NETWORK` build switch: controls whether the socket API is compiled in, enabled by default.
- `tests/test_socket.js` (all platforms, forced auto-termination).

**Files changed**: `quickjs-libc.c`, `Makefile`, `doc/os.d.ts` (and `globals.d.ts`/`std.d.ts` if needed), `examples/http_*.js`, new `tests/test_socket.js`. The master engine/intl/temporal and all other files are untouched.

---

## 2. Current Foundation

### 2.1 master libc event-loop framework (kept and extended)

| Component | Current form | This plan |
|------|------|------|
| `JSOSRWHandler` | `rw_func[2]` + `poll_fd_index` | Keep |
| `handle_posted_message` | 3 args `(rt,ctx,port)` | Keep |
| `JSWaker` POSIX | non-blocking pipe (read_fd/write_fd) | Keep |
| `JSWaker` Win | `CreateEvent` manual-reset | Change to loopback socketpair (isomorphic to the POSIX pipe, waitable by WSAPoll) |
| POSIX `js_os_poll` | dynamic `poll()`: `js_poll_expand`/`js_poll_add_poll_fd`, `poll_fd_index`, masks `POLLERR\|POLLHUP\|POLLNVAL\|POLLIN/POLLOUT`, one handler per round `goto done`, atomics waker read_fd as pollfd, signal dispatch | Keep the framework, insert socket pollfd + resolver waker pollfd |
| Win `js_os_poll` | `handles[64]` + WFMO; atomics waker appended at the end; `min_delay`∈[0,10000] (`JS_AtomicsPollWaiters`) | Rewrite as a WSAPoll dynamic array with unified readiness |
| `JSThreadState` | `atomics_async_waker`, POSIX `poll_fds`/`poll_fds_size` | Keep; add `os_sock_handlers`/`os_sock_handles` (registry)/resolver |
| `js_std_error_props` | EINVAL/EIO/EACCES/EEXIST/ENOSPC/ENOSYS/EBUSY/ENOENT/EPERM/EPIPE/EBADF | Add ENOMEM/EMFILE/EINTR/ECANCELED and the socket errors (BSD names carrying the Winsock values on Win, plus the WSAE* names) |
| `js_std_init/free_handlers` | init lists, `js_waker_init(atomics)`, `JS_AtomicsSetAsyncWaker`, sab; free rw/signal/timers/rejected, `js_free_message_pipe`+port unlink, `js_waker_close(atomics)`, `free(poll_fds)` | Keep; add sock lists/registry, Win WSAStartup/Cleanup, resolver lifecycle (initialized on first request) |

master currently has **no socket code**; pr-405 provides the socket interface reference (`quickjs-libc.c` working tree).

### 2.3 Build switch `USE_NETWORK`

- `#ifndef USE_NETWORK` → `#define USE_NETWORK 1` in `quickjs-libc.c` (enabled by default). All socket code (structures, registry, resolver, sockaddr helpers, socket API, function-table entries and the matching parts of init/free) sits inside `#if USE_NETWORK`.
- Makefile: `CONFIG_NETWORK` (default `y`) → `-DUSE_NETWORK=1`, otherwise `-DUSE_NETWORK=0`; `make CONFIG_NETWORK=n` disables it, and `tests/test_socket.js` is then left out of `make test`.
- Behavior when disabled: the `os` module exports neither the socket functions nor the socket constants; `os.close` only takes the CRT close path; the event loop (timers, signals, atomics, worker ports, Win stdin) is unaffected.
- On Win the wakers (atomics, worker ports, stdin) are loopback socketpairs regardless of the switch, so Winsock and `-lws2_32` are always needed.
- `doc/os.d.ts` cannot be trimmed by a macro: the socket declarations exist unconditionally and the file header notes the `USE_NETWORK` dependency.

### 2.2 Engine compatibility & build/CI
- Engine API compatibility: `JS_GetArrayBuffer` accepts only ArrayBuffer/SAB (rejects DataView/TypedArray); `JS_NewPromiseCapability`/`JS_GetRuntimeOpaque`/`JS_ToCString/Int32/Int64/Uint32/Index`/`JS_NewArray/Object/Int32/Int64`/`JS_Call`/`JS_DupValue/FreeValue`/`JS_FreeValueRT`/`JS_AtomicsPollWaiters`/`js_waker_*`/`call_handler` are all available.
- CI already covers: `mingw-windows` (MinGW+Wine), `windows-msys` (MSYS2 UCRT64 native), `linux-asan/ubsan/msan`, `macos`, `freebsd`, `cosmopolitan`, `qemu-alpine`. `make test` includes `test_worker.js` (all platforms), `test_std.js` (POSIX).

---

## 3. Target Architecture

### 3.1 Unified readiness layer across both platforms

POSIX and Win share the same dispatch logic: each pending socket operation maps to one pollfd, the event mask is set by magic, `revents != 0` means ready, and the unified `handle_socket_message(ctx, sh)` is called.

- **Event masks**: ACCEPT/RECV/RECVFROM → POLLIN (Win POLLRDNORM); SEND/SENDTO → POLLOUT (Win POLLWRNORM); CONNECT → POLLIN|POLLOUT; RECV with MSG_OOB adds POLLPRI (out-of-band data is reported as POLLPRI, not POLLIN). In-band data and end of stream are reported as POLLIN only: when an OOB recv is woken that way without urgent data to read, the socket is not polled for data for 20 ms (only errors and hang-ups wake it, and the poll timeout is clamped to the end of the retry delay), then it is looked at again, so the wake-up does not repeat on every round and starve the loop. `WSAPoll` on Win has no POLLPRI (the whole call fails with WSAEINVAL), so on Win a recv with MSG_OOB is rejected up front with `-EOPNOTSUPP` and never enters the poll.
- **Building and dispatching the poll set**: `js_net_add_poll_fds` (socket operations + resolver waker), `js_net_poll_dispatch` (dispatches one ready socket operation), `js_net_poll_drain` (drains when the resolver waker is ready) and `js_net_pending` (whether socket operations or DNS requests are outstanding) are shared by the POSIX and Win `js_os_poll`.
- **POSIX**: master's dynamic pollfd framework, one pollfd per handler (no FD_SETSIZE limit).
- **Win**: `WSAPoll` dynamic array (no 64-handle cap), requires `_WIN32_WINNT >= 0x0600`; `winsock2.h`/`ws2tcpip.h` before `windows.h`.
- **CONNECT completion**: unified `getsockopt(SO_ERROR)` on both platforms.
- **Unified waker integration**: atomics_async_waker, each worker port's recv_pipe waker, and the resolver waker are all pollfds (POSIX read_fd / Win read_sock).
- **Signal dispatch**: both platforms dispatch `os_pending_signals` inside the loop (Win SIGINT etc. take effect).
- **min_delay**: `JS_AtomicsPollWaiters` delay + timers, clamped to [0,10000]; Sleep/min_delay when there is no fd.

**Win JSWaker = loopback socketpair**: `{SOCKET read_sock, write_sock}`; init creates a loopback TCP pair (set non-blocking); signal=send 1 byte; clear=recv drain; close=closesocket both ends. The worker message pipe waker benefits isomorphically.

**Win stdin (lazily created helper thread, only on `os.setReadHandler(0)`)**: stdin is not a socket and cannot be WSAPoll'd. The helper thread distinguishes the handle via `GetFileType`: a console (`FILE_TYPE_CHAR`) uses `WaitForSingleObject(hStdin,50ms)` to poll the stop flag and only calls `ReadFile` when ready (the idle state responds to stop promptly without relying on I/O cancellation); pipe/disk uses blocking `ReadFile`. Data is appended to a mutex-protected buffer + `js_waker_signal`; the main loop WSAPoll-waits on the stdin waker and calls `rw_func[0]` when ready; `os.read(0)` drains from the buffer (empty and not EOF → -EAGAIN, EOF → 0). **The waker is level-triggered**: it stays readable while data is buffered or EOF has been reached, and `os.read(0)` calls `js_waker_clear` under the mutex only once the buffer is drained and EOF has not been reached (the thread signals outside the mutex, so no event is lost). This matches poll() on a POSIX pipe: a handler is expected to read until -EAGAIN; after EOF the handler keeps being called until it is removed. If memory runs out while growing the buffer, the thread reports EOF and exits instead of dropping input. Stop sets stop + `CancelSynchronousIo` (thread, the correct cancel API for synchronous ReadFile) + `CancelIoEx` (handle, covers pipe/disk) → bounded join (250ms); on timeout the shared state is orphaned and kept allocated (not freed, to avoid UAF; the thread exits when input arrives or the process ends), so teardown never hangs indefinitely. Dispatch is by revents, eliminating unconditional stdin preemption.

### 3.2 Handle management: intptr_t + per-runtime registry

- Internal handles are uniformly `intptr_t` (`JSOSSockHandler.sockfd` is intptr_t); **all** socket APIs use `JS_ToInt64` to read handles, and `socket()`/`accept()` return via `JS_NewInt64`. The JS-facing value = the real OS handle (Int64 safely carries intptr_t), no truncation.
- The per-runtime registry `os_sock_handles` (entries `{link, intptr_t handle}`) records every live socket created by this runtime.
- Every socket API (sync and async) checks the registry first: a handle that is not a live socket of this runtime returns `-EBADF` right away (the async operations reject), so an unknown handle is never handed to `poll`/`WSAPoll`.
- `os.close(x)`: look up the registry — a hit takes the socket path (cancel pending operations on the same handle → `closesocket`/`close` → remove from registry); a miss takes CRT close. Registry membership is the authoritative criterion for a socket (no `getsockopt(SO_TYPE)` probe needed). A miss outside the `int` range (a CRT fd is an int) returns `-EBADF` instead of truncating.
- A POSIX handle is an fd, naturally consistent with `os.read/write/close`; Win SOCKET and CRT fd belong to different namespaces, authoritatively distinguished by the registry.
- `free_handlers`: walk the registry closing+freeing, walk the handlers canceling+freeing.

### 3.3 Asynchronous DNS resolver

A single persistent resolver thread (lazily created) + mutex/cond + pending/done queues + JSWaker to drain back on the main loop.

```
JSResolver { pthread_t thread; mutex; cond; list pending; list done; JSWaker waker; atomic_int stop; BOOL started; int outstanding; }
request { link; type; node/service/host string copies (C); hints/flags (C); C result (addrinfo* or sockaddr+host/service); int err; JSValue resolve, reject;  /* touched only on the main thread */ }
```

- **The thread touches only C data**: wait cond → pop pending → `getaddrinfo`/`getnameinfo` (blocking, off the main loop) → C result into done (mutex) → `js_waker_signal`. It never calls JS APIs or touches JSValue refcounts.
- **Main-loop drain**: poll/WSAPoll includes the resolver waker; ready → take done → build the JS result → `JS_Call(resolve/reject)` (DupValue before call, free-after-call) → `JS_FreeValueRT` → free C data → `outstanding--`.
- **Async entry**: create promise → DupValue resolve/reject → copy arguments into the C request → enqueue pending (`outstanding++`) → signal cond → return promise.
- **Natural-exit criterion**: `outstanding` = number of submitted-but-not-drained requests, modified only on the main thread (submit +1 / drain -1, the thread never touches it). The "no more events" condition on both platforms uses `outstanding==0`; **the thread's started flag does not participate in the exit criterion** — this avoids a persistent thread flag preventing the script from exiting naturally; the loop keeps waiting only while DNS is outstanding, preserving fire-and-forget completion.
- **Lifecycle**: the mutex/cond/waker/thread are all created on the **first request** (`js_resolver_start`; if any step fails, the parts already created are rolled back and an error is reported), so a runtime that never uses DNS holds no thread and no socket. `free_handlers` sets stop → broadcast → join → cleans up leftover pending/done (`JS_FreeValueRT`+free C) → `js_waker_close` → destroys mutex/cond; before WSACleanup and free(ts). The join has no timeout: it ends once the `getaddrinfo` in progress returns.
- **Serial service**: a single thread processes requests one at a time, so a slow lookup delays every request queued behind it (head-of-line blocking).
- Synchronous `getaddrinfo`/`getnameinfo` are kept for simple scenarios.

### 3.4 Ownership model: per-runtime

A socket is owned by the runtime that created it (`os_sock_handlers`/registry hang off the per-runtime `JSThreadState`, each worker has its own event loop; consistent with `os.setReadHandler` etc.). An Int64 handle can be passed by value via `postMessage`, but polling/ownership does not transfer with the value. The d.ts notes that a handle is valid only within the creating runtime.

### 3.5 Concurrency scale

The poll set is rebuilt every round and `js_poll_add_poll_fd` de-duplicates fds with a linear scan (de-duplication is required because macOS `poll()` reports revents on only one of several duplicate-fd entries), so building the poll set costs O(n²) in the number of pending operations; registry and handler-list lookups are linear too. The cost is negligible at moderate concurrency; **large-scale concurrency is not a target yet** — an fd-indexed hash table would be needed there.

---

## 4. API Design

### 4.1 Function table

> Buffer APIs are uniformly **ArrayBuffer-only** (consistent with the engine/os.read/write). Handle `SocketHandle = Branded<number,"SocketHandle">`. `Result<T> = T | NegativeErrno`. An optional argument passed explicitly as `undefined` is treated as "not given", i.e. it takes its default.

| Function | length | Signature |
|------|------|------|
| `socket` | 3 | `(domain, type, protocol?) → Result<SocketHandle>` |
| `bind` | 2 | `(sock, addr) → Result<0>` |
| `listen` | 2 | `(sock, backlog?) → Result<0>` (backlog defaults to SOMAXCONN) |
| `accept` | 1 | `(sock) → Promise<[SocketHandle, SocketAddr]>` |
| `connect` | 2 | `(sock, addr) → Promise<0>` |
| `recv` | 5 | `(sock, buf, length?, offset?, flags?) → Promise<number>` |
| `send` | 5 | `(sock, buf, length?, offset?, flags?) → Promise<number>` |
| `recvfrom` | 5 | `(sock, buf, length?, offset?, flags?) → Promise<[number, SocketAddr]>` |
| `sendto` | 6 | `(sock, addr, buf, length?, offset?, flags?) → Promise<number>` |
| `shutdown` | 2 | `(sock, how) → Result<0>` |
| `getsockopt` | 4 | `(sock, optname, optval, level?) → Result<number>` (returns optlen, level defaults to SOL_SOCKET; an empty optval returns `-EINVAL`) |
| `setsockopt` | 4 | `(sock, optname, optval, level?) → Result<0>` (an empty optval returns `-EINVAL`) |
| `getsockname` | 1 | `(sock) → Result<SocketAddr>` |
| `getpeername` | 1 | `(sock) → Result<SocketAddr>` |
| `getaddrinfo` | 2 | `(node, hints?) → Result<SocketAddrInfo[]>` (`node` may be `null`: with AI_PASSIVE this yields the wildcard address to bind to) |
| `getaddrinfoAsync` | 2 | `(node, hints?) → Promise<SocketAddrInfo[]>` (same) |
| `getnameinfo` | 2 | `(addr, flags?) → Result<{host,service}>` |
| `getnameinfoAsync` | 2 | `(addr, flags?) → Promise<{host,service}>` |
| `gethostname` | 0 | `() → Result<string>` |
| `inet_ntop` | 2 | `(family, addrBuf) → Result<string>` |
| `inet_pton` | 2 | `(family, str) → Result<ArrayBuffer>` |
| `socketpair` | 2 | `(domain?, type?) → Result<[SocketHandle,SocketHandle]>` (POSIX native; Win loopback TCP pair) |
| `close` | — | reuses `os.close` (registry authoritative distinction; out of the int range returns `-EBADF`) |

`length`/`offset` rules of the buffer operations (recv/send/recvfrom/sendto):

| Case | send / sendto | recv / recvfrom |
|------|------|------|
| `length` not given | the rest of the buffer from `offset` | same |
| `offset` beyond the buffer length | throws RangeError | throws RangeError |
| `offset + length` beyond the buffer | throws RangeError | throws RangeError |
| effective length 0 (empty buffer, or `offset` exactly at the end) | the promise completes with 0 right away, without waiting for writability | throws RangeError |
| the buffer shrinks while pending and the range no longer fits | reject `-EINVAL` | reject `-EINVAL` |

A zero length is refused in the recv direction because recv returning 0 already means the peer closed; returning 0 for a no-op would make the caller mistake "nothing read" for "connection closed".

### 4.2 Constants

- **socket basics**: AF_INET/AF_INET6/AF_UNIX (where the platform defines it), SOCK_STREAM/DGRAM/RAW, SOL_SOCKET, SO_REUSEADDR/RCVBUF/SNDBUF/ERROR/KEEPALIVE/BROADCAST, IPPROTO_IP/TCP/UDP/IPV6, TCP_NODELAY, SHUT_RD/WR/RDWR (Win=SD_RECEIVE/SD_SEND/SD_BOTH).
- **multicast**: IP_ADD/DROP_MEMBERSHIP, IP_MULTICAST_IF/TTL/LOOP, IPV6_JOIN/LEAVE_GROUP, IPV6_MULTICAST_IF/HOPS/LOOP.
- **sockopt extensions (platform-guarded)**: IPV6_V6ONLY, SO_REUSEPORT (POSIX), SO_LINGER, SO_RCVTIMEO/SO_SNDTIMEO, SO_ACCEPTCONN, SO_TYPE, SO_PROTOCOL, SO_DOMAIN, IP_TTL, IP_TOS, TCP_KEEPIDLE/TCP_KEEPINTVL/TCP_KEEPCNT (POSIX).
- **MSG_***: MSG_PEEK/OOB/DONTWAIT/WAITALL/TRUNC/NOSIGNAL (platform-guarded; stored in `sh->flags`, default 0).
- **AI_***: AI_PASSIVE/CANONNAME/NUMERICHOST/NUMERICSERV/V4MAPPED/ALL/ADDRCONFIG (hints.ai_flags).
- **NI_***: NI_NUMERICHOST/NUMERICSERV/NOFQDN/NAMEREQD/DGRAM.
- **EAI_***: EAI_AGAIN/BADFLAGS/FAIL/FAMILY/MEMORY/NONAME/SERVICE/SOCKTYPE/SYSTEM/OVERFLOW.
- **errno**:
  - generic: ENOMEM/EMFILE/EINTR/ECANCELED (ECANCELED uses an `#ifndef` fallback definition).
  - the socket errors are exported under their BSD names: EAGAIN/EWOULDBLOCK/EINPROGRESS/ECONNREFUSED/ECONNRESET/ECONNABORTED/ETIMEDOUT/EADDRINUSE/EADDRNOTAVAIL/ENOTCONN/ENOTSOCK/ENETUNREACH/ENETDOWN/EHOSTUNREACH/EOPNOTSUPP/ESHUTDOWN/EMSGSIZE/EISCONN/EALREADY/EAFNOSUPPORT/EPROTONOSUPPORT/ENOPROTOOPT/ENOBUFS/EFAULT.
  - on Win these names carry the **Winsock values** (what the socket API actually reports, e.g. ECONNREFUSED=WSAECONNREFUSED; EAGAIN=WSAEWOULDBLOCK) and the corresponding WSAE* names are exported too. EINVAL keeps its CRT value; the socket API reports WSAEINVAL on Win.
  - JS code therefore compares socket errors under the same name on both platforms (e.g. `-std.Error.ECONNREFUSED`).

### 4.3 d.ts types
`SocketHandle`, `SocketAddrInfo` (with socktype), `HintAddr` (with `flags?`), `NameInfo` ({host,service}), `MsgFlags`/`AddrInfoFlags`/`NameInfoFlags` branded types; the above constant declarations; all function signatures; recv/send/recvfrom/sendto include `flags?`.

---

## 5. Key Behavior Specifications

| Topic | Specification |
|------|------|
| Handles | Carried as intptr_t, passed as Int64 in JS, consistent across the whole table (socket/bind/listen/accept/connect/recv/send/recvfrom/sendto/shutdown/getsockopt/setsockopt/getsockname/getpeername/close/sock_cancel), no truncation; any socket operation on a handle that is not a live socket of this runtime returns `-EBADF` right away (the async operations reject) |
| Registry/close | socket()/accept() register; os.close looks up the table to authoritatively distinguish socket/CRT; before closing, cancel pending on the same handle (reject `-ECANCELED`); a miss outside the int range returns `-EBADF`; free_handlers cleans up everything |
| accept | The new handle is made non-blocking by `js_sock_setup` (set explicitly on both platforms; on failure it is closed and the error reported as -errno) and registered; if building the result fails, the new handle is unregistered and closed so that it does not leak invisibly to JS |
| connect | Immediate failure returns a promise via `reject(-errno)` (no synchronous throw); EINPROGRESS/WSAEWOULDBLOCK and EALREADY are treated as async in-progress (wait for writability, then decide via SO_ERROR); EINTR is retried; EISCONN counts as connected |
| recv/send length | Rules in the table of §4.1 (out of range throws RangeError; an empty send completes with 0; an empty recv throws RangeError; a buffer that shrinks while pending so the range no longer fits → `-EINVAL`); EOF expressed by recv returning 0; buffer detach → `-EINVAL`; Win length clamped to INT_MAX |
| recv/send flags | Optional trailing flags (MSG_*), default 0 for backward compatibility; RECV with MSG_OOB waits for POLLPRI (POSIX only: `WSAPoll` on Win has no POLLPRI, a recv with MSG_OOB rejects with `-EOPNOTSUPP`); an OOB recv stays pending until urgent data is read: woken by in-band data or end of stream without urgent data it is not dispatched again (data readiness is paused for 20 ms, urgent data arriving meanwhile is read within about 20 ms), end of stream resolves it with 0, a hang-up or error settles it with `SO_ERROR` (0 if none); MSG_WAITALL is dropped on Win (non-blocking Winsock rejects the flag) |
| SIGPIPE | On POSIX send/sendto always carry MSG_NOSIGNAL (where defined); platforms with SO_NOSIGPIPE (macOS/FreeBSD) set that option when the socket is created. Writing to a closed peer rejects with `-EPIPE`; the process is not terminated by SIGPIPE. On a platform with neither, the behavior is as if nothing were set; `os.signal(os.SIGPIPE, undefined)` ignores it there |
| getaddrinfo | Keep the head pointer, `freeaddrinfo(whole chain)` on both success/failure paths; hints include service/family/socktype/ai_flags; `node` may be `null`; errors return -EAI_* (exported) |
| getnameinfo | No socket context: when `addr.family` is omitted it is taken from the address text (`:` present → AF_INET6, else AF_INET) |
| errno cross-platform | js_get_sockerrno: Win `-WSAGetLastError()`, POSIX `-errno`; the socket errors are exported under BSD names carrying the Winsock values on Win (§4.2); JS compares with the `std.Error.E*` constants (do not hardcode numbers). EAI_* share the numeric space with errno, so compare DNS errors with `os.EAI_*` only and do not interpret them with `std.strerror`. On Win `std.strerror` translates Winsock values (>= WSABASEERR) with FormatMessage and leaves the rest to the CRT |
| Buffer keep-alive | C holds bufval/resolve/reject references (ref_count>0 acts as an external root); resolve/reject are called through `js_call_settle` (DupValue before call, free-after-call; promise reactions are async jobs, no synchronous user code) |
| Signals/atomics | Signal dispatch on both platforms; atomics waker/port waker/resolver waker uniformly integrated into the readiness layer |
| Natural exit | The event loop does not exit while the socket operation list is non-empty or `resolver.outstanding>0` (`js_net_pending`); the thread started flag does not participate; the script can exit naturally after async DNS completes |
| Win stdin waker | Level-triggered: readable while data is buffered or at EOF; the signal is cleared by `os.read(0)` only once the buffer is drained and EOF has not been reached (§3.1) |
| Win poll fallback | When `WSAPoll` returns SOCKET_ERROR the error is reported once and the round returns after `Sleep(10)`; the poll set is rebuilt every round, so a failure cannot spin |
| sockopt buffer | An empty (length 0) optval makes `getsockopt`/`setsockopt` return `-EINVAL` (some stacks silently ignore an empty buffer) |
| Win stdin teardown | Console wait polls stop; `CancelSynchronousIo`+`CancelIoEx`+bounded join (250ms), on timeout orphan and keep the state, never hangs indefinitely |
| Design boundaries | per-runtime ownership (§3.4); ArrayBuffer-only; multicast options use an ArrayBuffer of exactly the option size (e.g. ip_mreq 8 bytes); concurrency scale see §3.5 |
| Known platform differences | On Win a UDP datagram larger than the buffer reports WSAEMSGSIZE, on POSIX it is truncated successfully; IPv6 link-local addresses have no scope_id support (the address object has no scope field); on Win `setReadHandler` only handles fd 0, sockets always use the promise APIs (recv/accept etc.); the Win stdin helper buffer has no upper bound (input keeps accumulating while `os.read(0)` is not consumed) |

---

## 6. Implementation Steps

> Foundation=`master:quickjs-libc.c`; interface reference=pr-405 working tree. Comments describe only the current state. Each step: Read re-check + corresponding static-checklist item.

- **Step 0 branch**: `git switch -c pr-405-onto-master master`.
- **Step 1 structures**: `USE_NETWORK` default (before the includes); winsock headers (before windows.h) + `_WIN32_WINNT>=0x0600`, with `ws2tcpip.h` and the POSIX socket headers included per the switch; `MagicSocket` enum; `JSOSSockHandler` (intptr_t sockfd + poll_fd_index + flags + length/offset/bufval/sockaddr/resolve/reject); registry entry `JSOSockHandle`; `JSThreadState` adds os_sock_handlers/os_sock_handles/resolver. Keep master rw_func[2]/atomics/poll_fds.
- **Step 2 helpers/errno**: `JS_ToSockaddrStruct`/`JS_ToSockaddrObj` (memset/family defaults from getsockname or inferred from the address text/inet_pton/port≤65535/inet_ntop); `js_get_sockerrno`; complete error_props (§4.2).
- **Step 3 registry+lifecycle+close**: registry add/remove/lookup; `free_sock_handler` (does not close fd); `js_os_sock_cancel` (intptr_t, reject -ECANCELED); `js_os_close` table lookup distinction + cancel pending + `-EBADF` outside the int range.
- **Step 4 unified handle_socket_message**: `(ctx,sh)` on both platforms; buffer re-validation (detached, or the range no longer valid → -EINVAL); recv/send/recvfrom/sendto pass sh->flags, send/sendto add MSG_NOSIGNAL, Win drops MSG_WAITALL and clamps the length; CONNECT getsockopt(SO_ERROR); ACCEPT made non-blocking and registered through `js_sock_setup`; early exit on `JS_SOCK_WOULDBLOCK`; settlement through `js_call_settle`.
- **Step 5 POSIX poll**: add `js_net_pending` to the empty check; after rw and before port, `js_net_add_poll_fds` adds the pollfds of the socket operations and the resolver waker; dispatch: socket → `js_net_poll_dispatch`, resolver waker → `js_net_poll_drain`.
- **Step 6 Win WSAPoll**: JSWaker changed to socketpair; dynamic WSAPOLLFD array (socket/atomics/port/resolver/stdin waker); dispatch by revents (socket → `js_net_poll_dispatch`, port → handle_posted_message 3 args, atomics → js_waker_clear, resolver → `js_net_poll_drain`, stdin → rw_func[0]); signal dispatch; min_delay; stdin helper thread + `os.read(0)` buffer drain and waker clearing.
- **Step 7 API+funcs+constants**: all §4.1 functions (intptr_t/JS_ToInt64/JS_NewInt64, socket()/accept() register in the registry); `js_sock_setup` (non-blocking + SO_NOSIGPIPE); getaddrinfo whole-chain free + ai_flags; recv_send validated per the length rules, unknown handles, empty sends and (on Win) OOB recvs settled right away through `js_promise_settled`; explicit `undefined` arguments take their defaults; every socket API entry checks the registry; connect handles EINTR/EISCONN/EALREADY; getnameinfo/gethostname/inet_ntop/inet_pton/socketpair (the pair is unregistered and closed when building the result array fails); funcs table registered by length; constants per §4.2 (platform-guarded).
- **Step 8 async DNS**: resolver struct/thread/queues/waker (`js_resolver_start` creates all resources on the first request); getaddrinfoAsync/getnameinfoAsync; POSIX/Win readiness layer integrates the resolver waker.
- **Step 9 init/free**: init adds sock lists/registry + Win WSAStartup (exit(1) on failure) + resolver list heads and the lazy flag; free adds handlers cancel+free, registry close+free, resolver stop (join+cleanup+waker_close+destroy mutex/cond), Win WSACleanup (before free(ts)); keep master atomics waker/poll_fds/port unlink; WSAStartup/Cleanup symmetric.
- **Step 10 Makefile**: LIBS `else -lws2_32`; `CONFIG_NETWORK` (default y) → `-DUSE_NETWORK=1`; the test target adds `$(WINE) ./qjs$(EXE) tests/test_socket.js` when enabled (all platforms).
- **Step 11 d.ts/examples**: os.d.ts complete-set signatures (ArrayBuffer-only, multicast guidance, length rules and the `USE_NETWORK` note); examples/http_*.js adapted (handles passed transparently as Int64, can demonstrate getaddrinfoAsync); d.ts↔C↔example signatures consistent.
- **Step 12 tests**: tests/test_socket.js covers loopback TCP/UDP, IPv6 loopback, multiple concurrent operations on the same socket, getsockname/getpeername, get/setsockopt (with level), getaddrinfo sync+async (including a `null` node), getnameinfo sync+async (including the inferred family), gethostname, inet_ntop/pton round-trip, socketpair bidirectional, MSG_PEEK/WAITALL, MSG_OOB (POSIX reads the urgent byte, in-band data does not block other operations on the socket, end of stream settles with 0; Win rejects and the loop stays healthy), multicast smoke (8-byte ArrayBuffer join → loopback send/recv → leave), close canceling pending (reject -ECANCELED), a refused connection (-ECONNREFUSED), writing to a closed peer, negative handles (-EBADF), the length rules, explicit `undefined` arguments, a shrunken/detached buffer (-EINVAL), errno and EAI constant exports, `std.strerror` explaining the socket errors; a watchdog setTimeout forces an exit, normal completion exits naturally.

---

## 7. Verification

### 7.1 Static checklist (item-by-item check)
- [√] Every `#if USE_NETWORK/#endif` paired; with `USE_NETWORK=0` both POSIX and Win compile, the `os` module exports no socket API and the event loop behaves the same.
- [√] No `r_func`/`w_func` residue; `JSOSRWHandler` still rw_func[2]+poll_fd_index; `handle_posted_message` all 3 args.
- [√] `atomics_async_waker` integrated in init/free/POSIX poll/Win WSAPoll.
- [√] `JSOSSockHandler.sockfd` intptr_t + poll_fd_index + flags; whole table JS_ToInt64/JS_NewInt64; registry register/remove paired.
- [√] `handle_socket_message` unified (ctx,sh) on both platforms; no WSAEventSelect/JSOSSockEvent/os_sock_events/event_update/netEvents residue.
- [√] Win WSAPoll dynamic array, dispatch by revents, includes signal/atomics/resolver/port/stdin waker, no unconditional stdin.
- [√] Win JSWaker=socketpair, signal/clear/close correct, worker pipe waker consistent.
- [√] `#if _WIN32/#else/#endif` paired; winsock headers before windows.h; _WIN32_WINNT>=0x0600.
- [√] funcs length↔d.ts consistent; constant platform guards correct.
- [√] §5 behavior specs Read re-checked everywhere (handles/close/accept/connect/length/SIGPIPE/getaddrinfo/getnameinfo/errno).
- [√] Length rules: out of range throws RangeError at submission, empty recv throws RangeError, empty send completes right away; range no longer valid when ready → -EINVAL.
- [√] send/sendto carry MSG_NOSIGNAL; `js_sock_setup` sets SO_NOSIGPIPE where the platform has it.
- [√] Every socket API entry checks the registry and returns -EBADF for a handle that is not a live socket of this runtime (the async operations reject); `os.close` returns -EBADF outside the int range.
- [√] MSG_OOB: on POSIX the recv waits for POLLPRI and reads the urgent byte; woken by in-band data or end of stream without urgent data it pauses 20 ms (mask 0, poll timeout clamped), end of stream settles with 0 and a hang-up/error with SO_ERROR, so nothing spins and other operations on the socket are served; on Win the entry rejects -EOPNOTSUPP and the poll mask has no POLLPRI.
- [√] connect: EINTR is retried, EISCONN counts as connected, EALREADY waits for writability like in-progress.
- [√] `getsockopt`/`setsockopt` return -EINVAL for an empty optval.
- [√] resolver thread touches only C data; resolve/reject settled on the main thread only; resources created on the first request with step-by-step rollback on failure; free_handlers stop+join+cleanup before WSACleanup/free(ts).
- [√] Both platforms' no-more-events uses `js_net_pending` (socket operation list + `resolver.outstanding`, not started); submit/drain counts paired; script exits naturally after async DNS.
- [√] Win stdin console wait polls stop + `CancelSynchronousIo`/`CancelIoEx` + bounded join (250ms) + timeout orphan fallback.
- [v] The Win stdin waker is cleared by `os.read(0)` (under the mutex) once the buffer is drained and EOF has not been reached; the thread signals outside the mutex.
- [√] WSAStartup/Cleanup symmetric; ECANCELED exported and defined/fallback on Win.
- [√] Makefile LIBS else -lws2_32; CONFIG_NETWORK controls -DUSE_NETWORK and whether test_socket.js runs.

### 7.2 CI (primary means)
- POSIX: linux-asan/ubsan/msan catch memory issues; linux/macos/freebsd/cosmopolitan/qemu-alpine multi-platform.
- Windows: mingw-windows (Wine)+windows-msys (native) run make test (including test_socket.js); verify Wine WSAPoll, fix specific quirks targetedly.
- Regression: test_worker.js (atomics waker+port+Win socketpair waker), test_std.js (POSIX), test_loop.js.
- `CONFIG_NETWORK=n` is not covered by CI and has to be verified by a local build (§7.3).

### 7.3 Completion criteria
Static checklist all ✅; CI both platforms+sanitizers all green; test_socket.js auto-terminates and assertions pass; test_worker/test_std no regression; the four configurations `USE_NETWORK=1`/`0` × POSIX/Win all compile.

---

## 8. Execution Order
Step 0 branch → 1 structures → 2 helpers/errno → 3 registry+close → 4 unified handle_socket_message → 5 POSIX poll → 6 Win WSAPoll → 7 API+funcs+constants → 8 async DNS → 9 init/free → 10 Makefile → 11 d.ts/examples → 12 tests → 7.1 static re-check → Confirm Submission → CI verification.
