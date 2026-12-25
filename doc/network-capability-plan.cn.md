# 网络能力方案(需与英文版保持一致)

> 基于 pr-405 接口，在 master 上重构完整网络能力。本文以**当前现状**与**目标设计**为主。
> 原则：双平台统一、句柄安全、能力完整、非阻塞 DNS、全部行为规格明确。

---

## 1. 目标与范围

在 master（quickjs-ng 风格，VERSION `2026-06-04`）的 libc 事件循环框架上，构建完整的异步 socket 网络能力，接口取自 pr-405 并扩展为完整集。

**交付**：
- 完整 socket API（TCP/UDP、同步/异步、DNS 同步/异步、sockopt、组播、socketpair、inet 转换）。
- 双平台统一就绪层（POSIX `poll()` / Win `WSAPoll`）。
- intptr_t 句柄 + per-runtime 注册表。
- 非阻塞 DNS resolver 线程。
- `USE_NETWORK` 编译开关：控制 socket API 是否加入编译，默认开启。
- `tests/test_socket.js`（全平台、强制自动结束）。

**改动文件**：`quickjs-libc.c`、`Makefile`、`doc/os.d.ts`（必要时 `globals.d.ts`/`std.d.ts`）、`examples/http_*.js`、新增 `tests/test_socket.js`。master 引擎/intl/temporal 及其余文件不动。

---

## 2. 现状底座

### 2.1 master libc 事件循环框架（保留并扩展）

| 组件 | 当前形态 | 本方案 |
|------|------|------|
| `JSOSRWHandler` | `rw_func[2]` + `poll_fd_index` | 保留 |
| `handle_posted_message` | 3 参 `(rt,ctx,port)` | 保留 |
| `JSWaker` POSIX | 非阻塞 pipe（read_fd/write_fd） | 保留 |
| `JSWaker` Win | `CreateEvent` 手动复位 | 改为 loopback socketpair（与 POSIX pipe 同构，供 WSAPoll 等待） |
| POSIX `js_os_poll` | 动态 `poll()`：`js_poll_expand`/`js_poll_add_poll_fd`、`poll_fd_index`、掩码 `POLLERR\|POLLHUP\|POLLNVAL\|POLLIN/POLLOUT`、每轮一个 handler `goto done`、atomics waker read_fd 作 pollfd、信号分发 | 保留框架，插入 socket pollfd + resolver waker pollfd |
| Win `js_os_poll` | `handles[64]` + WFMO；atomics waker 末尾追加；`min_delay`∈[0,10000]（`JS_AtomicsPollWaiters`） | 重写为 WSAPoll 动态数组统一就绪 |
| `JSThreadState` | `atomics_async_waker`、POSIX `poll_fds`/`poll_fds_size` | 保留；新增 `os_sock_handlers`/`os_sock_handles`(注册表)/resolver |
| `js_std_error_props` | EINVAL/EIO/EACCES/EEXIST/ENOSPC/ENOSYS/EBUSY/ENOENT/EPERM/EPIPE/EBADF | 补 ENOMEM/EMFILE/EINTR/ECANCELED 与 socket 错误码（BSD 名，Win 取 Winsock 值，并导出 WSAE* 名） |
| `js_std_init/free_handlers` | init 链表、`js_waker_init(atomics)`、`JS_AtomicsSetAsyncWaker`、sab；free rw/signal/timers/rejected、`js_free_message_pipe`+port 解链、`js_waker_close(atomics)`、`free(poll_fds)` | 保留；加 sock 链表/注册表、Win WSAStartup/Cleanup、resolver 生命周期（首次请求时初始化） |

master 当前**无 socket 代码**；pr-405 提供 socket 接口参考（`quickjs-libc.c` 工作树）。

### 2.3 编译开关 `USE_NETWORK`

- `quickjs-libc.c` 中 `#ifndef USE_NETWORK` → `#define USE_NETWORK 1`（默认开启）。全部 socket 代码（结构体、注册表、resolver、sockaddr 工具、socket API、函数表项、init/free 中的对应段）置于 `#if USE_NETWORK` 内。
- Makefile：`CONFIG_NETWORK`（默认 `y`）→ `-DUSE_NETWORK=1`，否则 `-DUSE_NETWORK=0`；`make CONFIG_NETWORK=n` 关闭，此时 `tests/test_socket.js` 不参与 `make test`。
- 关闭后的行为：`os` 模块不导出 socket 函数与 socket 常量；`os.close` 只走 CRT close；事件循环（timer、signal、atomics、worker port、Win stdin）不受影响。
- Win 上 waker（atomics、worker port、stdin）基于 loopback socketpair，与开关无关，始终需要 Winsock 与 `-lws2_32`。
- `doc/os.d.ts` 无法按宏裁剪，socket 声明无条件存在，文件头注明依赖 `USE_NETWORK`。

### 2.2 引擎兼容与构建/CI
- 引擎 API 兼容：`JS_GetArrayBuffer` 仅接受 ArrayBuffer/SAB（拒绝 DataView/TypedArray）；`JS_NewPromiseCapability`/`JS_GetRuntimeOpaque`/`JS_ToCString/Int32/Int64/Uint32/Index`/`JS_NewArray/Object/Int32/Int64`/`JS_Call`/`JS_DupValue/FreeValue`/`JS_FreeValueRT`/`JS_AtomicsPollWaiters`/`js_waker_*`/`call_handler` 均具备。
- CI 已覆盖：`mingw-windows`（MinGW+Wine）、`windows-msys`（MSYS2 UCRT64 原生）、`linux-asan/ubsan/msan`、`macos`、`freebsd`、`cosmopolitan`、`qemu-alpine`。`make test` 含 `test_worker.js`（全平台）、`test_std.js`（POSIX）。

---

## 3. 目标架构

### 3.1 双平台统一就绪层

POSIX 与 Win 共用同一分发逻辑：每个 pending socket 操作对应一个 pollfd，按 magic 设事件掩码，`revents != 0` 即就绪，调用统一的 `handle_socket_message(ctx, sh)`。

- **事件掩码**：ACCEPT/RECV/RECVFROM → POLLIN（Win POLLRDNORM）；SEND/SENDTO → POLLOUT（Win POLLWRNORM）；CONNECT → POLLIN|POLLOUT；RECV 带 MSG_OOB 时追加 POLLPRI（带外数据只报 POLLPRI，不报 POLLIN）。带内数据与 EOF 只报 POLLIN：OOB recv 被这样唤醒却读不到紧急数据时，20ms 内不再轮询该 socket 的数据就绪（只保留错误/挂断唤醒，poll 超时钳到退避到期），到期再看一次，避免每轮重派发造成空转与饿死。Win 的 `WSAPoll` 没有 POLLPRI（整个调用以 WSAEINVAL 失败），所以 Win 上带 MSG_OOB 的 recv 在入口直接 reject `-EOPNOTSUPP`，不进入 poll。
- **poll 集的构建与分发**：`js_net_add_poll_fds`（socket 操作 + resolver waker）、`js_net_poll_dispatch`（分发一个就绪的 socket 操作）、`js_net_poll_drain`（resolver waker 就绪时 drain）、`js_net_pending`（是否有未完成的 socket 操作或 DNS 请求），POSIX 与 Win 的 `js_os_poll` 共用。
- **POSIX**：master 动态 pollfd 框架，每 handler 一个 pollfd（无 FD_SETSIZE 限制）。
- **Win**：`WSAPoll` 动态数组（无 64 句柄上限），需 `_WIN32_WINNT >= 0x0600`；`winsock2.h`/`ws2tcpip.h` 在 `windows.h` 前。
- **CONNECT 完成判定**：双平台统一 `getsockopt(SO_ERROR)`。
- **waker 统一接入**：atomics_async_waker、各 worker port 的 recv_pipe waker、resolver waker 均作为 pollfd（POSIX read_fd / Win read_sock）。
- **信号分发**：双平台均在循环内分发 `os_pending_signals`（Win SIGINT 等生效）。
- **min_delay**：`JS_AtomicsPollWaiters` delay + timers，钳制 [0,10000]；无 fd 时 Sleep/min_delay。

**Win JSWaker = loopback socketpair**：`{SOCKET read_sock, write_sock}`；init 创建 loopback TCP 对（设非阻塞）；signal=send 1 字节；clear=recv drain；close=closesocket 两端。worker message pipe waker 同构受益。

**Win stdin（懒创建辅助线程，仅 `os.setReadHandler(0)` 时）**：stdin 非 socket，无法 WSAPoll。辅助线程按 `GetFileType` 区分句柄：控制台（`FILE_TYPE_CHAR`）用 `WaitForSingleObject(hStdin,50ms)` 轮询 stop、仅就绪时 `ReadFile`（空闲态可及时响应 stop，无需依赖 I/O 取消）；管道/磁盘阻塞 `ReadFile`。数据追加 mutex 保护的 buffer + `js_waker_signal`；主循环 WSAPoll 等待 stdin waker，就绪调 `rw_func[0]`；`os.read(0)` 从 buffer drain（空且未 EOF→-EAGAIN，EOF→0）。**waker 是 level-triggered 的**：只要缓冲区有数据或已 EOF 就保持可读，`os.read(0)` 在锁内取空缓冲区且未 EOF 时才 `js_waker_clear`（线程在锁外 signal，不会丢事件）。与 POSIX 管道的 poll 语义一致：handler 应读到 -EAGAIN；EOF 后 handler 持续被调用，直到被注销。缓冲区增长时若内存不足，线程报 EOF 并退出，而不是丢弃输入。停止置 stop + `CancelSynchronousIo`(线程，同步 ReadFile 的正确取消 API) + `CancelIoEx`(句柄，覆盖管道/磁盘) → 有界 join(250ms)；超时则孤儿化保留共享状态（不 free，避免 UAF；线程随输入到达或进程结束退出），teardown 永不无限挂起。按 revents 分发，杜绝无条件 stdin 抢占。

### 3.2 句柄管理：intptr_t + per-runtime 注册表

- 内部句柄统一 `intptr_t`（`JSOSSockHandler.sockfd` 为 intptr_t）；**全部** socket API 用 `JS_ToInt64` 取句柄，`socket()`/`accept()` 用 `JS_NewInt64` 返回。JS 面向值=真实 OS 句柄（Int64 安全承载 intptr_t），无截断。
- per-runtime 注册表 `os_sock_handles`（条目 `{link, intptr_t handle}`）记录本 runtime 创建的所有存活 socket。
- 每个 socket API（同步与异步）都先查注册表：句柄不是本 runtime 的存活 socket 时立即返回 `-EBADF`（异步操作 reject），不把未知句柄交给 `poll`/`WSAPoll`。
- `os.close(x)`：查注册表——命中走 socket 路径（取消同句柄 pending 操作→`closesocket`/`close`→移除注册表）；未命中走 CRT close。注册表成员资格是 socket 的权威判据（无需 `getsockopt(SO_TYPE)` 探针）。未命中且句柄超出 `int` 范围（CRT fd 是 int）时返回 `-EBADF`，不做截断。
- POSIX 句柄即 fd，与 `os.read/write/close` 天然一致；Win SOCKET 与 CRT fd 属不同命名空间，注册表权威区分。
- `free_handlers`：遍历注册表关闭+free、遍历 handlers 取消+free。

### 3.3 异步 DNS resolver

单持久 resolver 线程（懒创建）+ mutex/cond + pending/done 队列 + JSWaker 回主循环 drain。

```
JSResolver { pthread_t thread; mutex; cond; list pending; list done; JSWaker waker; atomic_int stop; BOOL started; int outstanding; }
请求 { link; type; node/service/host 字符串副本(C); hints/flags(C); C 结果(addrinfo* 或 sockaddr+host/service); int err; JSValue resolve, reject;  /* 仅主线程操作 */ }
```

- **线程只碰 C 数据**：wait cond→pop pending→`getaddrinfo`/`getnameinfo`（阻塞，离开主循环）→C 结果入 done（mutex）→`js_waker_signal`。绝不调用 JS API、不动 JSValue refcount。
- **主循环 drain**：poll/WSAPoll 含 resolver waker；就绪→取 done→构建 JS 结果→`JS_Call(resolve/reject)`（DupValue 后调用，free-after-call）→`JS_FreeValueRT`→free C 数据→`outstanding--`。
- **Async 入口**：创建 promise→DupValue resolve/reject→拷贝参数到 C 请求→enqueue pending（`outstanding++`）→signal cond→返回 promise。
- **自然退出判据**：`outstanding`=已提交未 drain 的请求数，仅主线程改（submit +1 / drain -1，线程不碰）。双平台 "no more events" 条件用 `outstanding==0`，**线程 started 不参与退出判据**——避免持久线程标志阻止脚本自然退出；有未完成 DNS 才继续等，保留 fire-and-forget 完成能力。
- **生命周期**：mutex/cond/waker/线程均在**首次请求**时创建（`js_resolver_start`，任一步失败则回滚已创建的部分并报错），未使用 DNS 的 runtime 不占线程与 socket。`free_handlers` 置 stop→broadcast→join→清理 pending/done 残留（`JS_FreeValueRT`+free C）→`js_waker_close`→销毁 mutex/cond；在 WSACleanup 与 free(ts) 之前。join 无超时：正在执行的 `getaddrinfo` 返回后才结束。
- **串行服务**：单线程逐个处理请求，一个慢查询会延迟排在后面的全部请求（队头阻塞）。
- 同步 `getaddrinfo`/`getnameinfo` 保留供简单场景。

### 3.4 所有权模型：per-runtime

socket 归创建它的 runtime 所有（`os_sock_handlers`/注册表挂在 per-runtime `JSThreadState`，每个 worker 独立事件循环；与 `os.setReadHandler` 等一致）。Int64 句柄可经 `postMessage` 传值，但 polling/属主不随值转移。d.ts 注明句柄仅在创建 runtime 内有效。

### 3.5 并发规模

poll 集每轮重建，`js_poll_add_poll_fd` 用线性扫描对 fd 去重（macOS `poll()` 对重复 fd 只在一个条目上报 revents，去重是必需的），因此构建 poll 集的开销是 pending 操作数的 O(n²)；注册表与 handler 链表的查找也是线性的。中等并发下开销可忽略；**大规模并发暂不是目标**，需要时再引入按 fd 索引的哈希表。

---

## 4. API 设计

### 4.1 函数表

> 缓冲 API 一律 **ArrayBuffer-only**（与引擎/os.read/write 一致）。句柄 `SocketHandle = Branded<number,"SocketHandle">`。`Result<T> = T | NegativeErrno`。显式传入 `undefined` 的可选参数按“未传”处理，与缺省值等价。

| 函数 | length | 签名 |
|------|------|------|
| `socket` | 3 | `(domain, type, protocol?) → Result<SocketHandle>` |
| `bind` | 2 | `(sock, addr) → Result<0>` |
| `listen` | 2 | `(sock, backlog?) → Result<0>`（backlog 缺省 SOMAXCONN） |
| `accept` | 1 | `(sock) → Promise<[SocketHandle, SocketAddr]>` |
| `connect` | 2 | `(sock, addr) → Promise<0>` |
| `recv` | 5 | `(sock, buf, length?, offset?, flags?) → Promise<number>` |
| `send` | 5 | `(sock, buf, length?, offset?, flags?) → Promise<number>` |
| `recvfrom` | 5 | `(sock, buf, length?, offset?, flags?) → Promise<[number, SocketAddr]>` |
| `sendto` | 6 | `(sock, addr, buf, length?, offset?, flags?) → Promise<number>` |
| `shutdown` | 2 | `(sock, how) → Result<0>` |
| `getsockopt` | 4 | `(sock, optname, optval, level?) → Result<number>`（返回 optlen，level 缺省 SOL_SOCKET；空 optval 返回 `-EINVAL`） |
| `setsockopt` | 4 | `(sock, optname, optval, level?) → Result<0>`（空 optval 返回 `-EINVAL`） |
| `getsockname` | 1 | `(sock) → Result<SocketAddr>` |
| `getpeername` | 1 | `(sock) → Result<SocketAddr>` |
| `getaddrinfo` | 2 | `(node, hints?) → Result<SocketAddrInfo[]>`（`node` 可为 `null`：配合 AI_PASSIVE 得到可 bind 的通配地址） |
| `getaddrinfoAsync` | 2 | `(node, hints?) → Promise<SocketAddrInfo[]>`（同上） |
| `getnameinfo` | 2 | `(addr, flags?) → Result<{host,service}>` |
| `getnameinfoAsync` | 2 | `(addr, flags?) → Promise<{host,service}>` |
| `gethostname` | 0 | `() → Result<string>` |
| `inet_ntop` | 2 | `(family, addrBuf) → Result<string>` |
| `inet_pton` | 2 | `(family, str) → Result<ArrayBuffer>` |
| `socketpair` | 2 | `(domain?, type?) → Result<[SocketHandle,SocketHandle]>`（POSIX 原生；Win loopback TCP 对） |
| `close` | — | 复用 `os.close`（注册表权威区分；超出 int 范围返回 `-EBADF`） |

缓冲操作（recv/send/recvfrom/sendto）的 `length`/`offset` 规则：

| 情形 | send / sendto | recv / recvfrom |
|------|------|------|
| `length` 未传 | 取 `offset` 到缓冲区末尾的剩余长度 | 同左 |
| `offset` 超过缓冲区长度 | 抛 RangeError | 抛 RangeError |
| `offset + length` 超出缓冲区 | 抛 RangeError | 抛 RangeError |
| 有效长度为 0（空缓冲区，或 `offset` 恰在末尾） | promise 立即以 0 完成，不等待可写 | 抛 RangeError |
| 等待期间缓冲区被缩小，范围不再有效 | reject `-EINVAL` | reject `-EINVAL` |

recv 方向的 0 长度被拒绝，是因为 recv 返回 0 已表示对端关闭，空操作返回 0 会让调用方把“没读”当成“连接关闭”。

### 4.2 常量

- **socket 基础**：AF_INET/AF_INET6/AF_UNIX（平台有定义时）、SOCK_STREAM/DGRAM/RAW、SOL_SOCKET、SO_REUSEADDR/RCVBUF/SNDBUF/ERROR/KEEPALIVE/BROADCAST、IPPROTO_IP/TCP/UDP/IPV6、TCP_NODELAY、SHUT_RD/WR/RDWR（Win=SD_RECEIVE/SD_SEND/SD_BOTH）。
- **组播**：IP_ADD/DROP_MEMBERSHIP、IP_MULTICAST_IF/TTL/LOOP、IPV6_JOIN/LEAVE_GROUP、IPV6_MULTICAST_IF/HOPS/LOOP。
- **sockopt 扩展（平台守卫）**：IPV6_V6ONLY、SO_REUSEPORT(POSIX)、SO_LINGER、SO_RCVTIMEO/SO_SNDTIMEO、SO_ACCEPTCONN、SO_TYPE、SO_PROTOCOL、SO_DOMAIN、IP_TTL、IP_TOS、TCP_KEEPIDLE/TCP_KEEPINTVL/TCP_KEEPCNT(POSIX)。
- **MSG_***：MSG_PEEK/OOB/DONTWAIT/WAITALL/TRUNC/NOSIGNAL（平台守卫；存 `sh->flags`，缺省 0）。
- **AI_***：AI_PASSIVE/CANONNAME/NUMERICHOST/NUMERICSERV/V4MAPPED/ALL/ADDRCONFIG（hints.ai_flags）。
- **NI_***：NI_NUMERICHOST/NUMERICSERV/NOFQDN/NAMEREQD/DGRAM。
- **EAI_***：EAI_AGAIN/BADFLAGS/FAIL/FAMILY/MEMORY/NONAME/SERVICE/SOCKTYPE/SYSTEM/OVERFLOW。
- **errno**：
  - 通用：ENOMEM/EMFILE/EINTR/ECANCELED（ECANCELED 用 `#ifndef` 回退定义）。
  - socket 错误码以 BSD 名导出：EAGAIN/EWOULDBLOCK/EINPROGRESS/ECONNREFUSED/ECONNRESET/ECONNABORTED/ETIMEDOUT/EADDRINUSE/EADDRNOTAVAIL/ENOTCONN/ENOTSOCK/ENETUNREACH/ENETDOWN/EHOSTUNREACH/EOPNOTSUPP/ESHUTDOWN/EMSGSIZE/EISCONN/EALREADY/EAFNOSUPPORT/EPROTONOSUPPORT/ENOPROTOOPT/ENOBUFS/EFAULT。
  - Win 下这些名字取 **Winsock 值**（socket API 实际返回的值，如 ECONNREFUSED=WSAECONNREFUSED；EAGAIN=WSAEWOULDBLOCK），同时导出对应的 WSAE* 名。EINVAL 保持 CRT 值，socket API 在 Win 上返回的是 WSAEINVAL。
  - 因此 JS 代码在两个平台上用同一个名字比较 socket 错误（如 `-std.Error.ECONNREFUSED`）。

### 4.3 d.ts 类型
`SocketHandle`、`SocketAddrInfo`（含 socktype）、`HintAddr`（含 `flags?`）、`NameInfo`（{host,service}）、`MsgFlags`/`AddrInfoFlags`/`NameInfoFlags` branded 类型；上述常量声明；全部函数签名；recv/send/recvfrom/sendto 含 `flags?`。

---

## 5. 关键行为规格

| 主题 | 规格 |
|------|------|
| 句柄 | intptr_t 承载，JS 以 Int64 传递，全表一致（socket/bind/listen/accept/connect/recv/send/recvfrom/sendto/shutdown/getsockopt/setsockopt/getsockname/getpeername/close/sock_cancel），无截断；任何 socket 操作遇到非本 runtime 存活 socket 的句柄立即返回 `-EBADF`（异步操作 reject） |
| 注册表/close | socket()/accept() 登记；os.close 查表权威区分 socket/CRT；关闭前取消同句柄 pending（reject `-ECANCELED`）；未命中且超出 int 范围返回 `-EBADF`；free_handlers 全清理 |
| accept | 新句柄经 `js_sock_setup` 设非阻塞（双平台显式设置，失败则关闭并以 -errno reject）并登记注册表；构造结果失败时注销并关闭新句柄，不让它对 JS 不可见地泄漏 |
| connect | 立即失败以 `reject(-errno)` 返回 promise（不抛同步异常）；EINPROGRESS/WSAEWOULDBLOCK 与 EALREADY 视为异步进行中（等待可写后以 SO_ERROR 判定）；EINTR 重试；EISCONN 视为已连接 |
| recv/send 长度 | 规则见 §4.1 的长度规则表（越界抛 RangeError；空 send 立即完成 0；空 recv 抛 RangeError；等待期间缓冲区缩小不再满足范围 → `-EINVAL`）；EOF 由 recv 返回 0 表达；缓冲区 detach → `-EINVAL`；Win length 钳制 INT_MAX |
| recv/send flags | 可选尾部 flags（MSG_*），缺省 0 向后兼容；RECV 带 MSG_OOB 时等待 POLLPRI（仅 POSIX：Win 的 `WSAPoll` 无 POLLPRI，带 MSG_OOB 的 recv 直接 reject `-EOPNOTSUPP`）；OOB recv 一直 pending 到读到紧急数据：被带内数据/EOF 唤醒而无紧急数据时不重复派发（数据就绪退避 20ms，期间到达的紧急数据最迟约 20ms 后读到），EOF 以 0 结算，挂断/出错以 `SO_ERROR`（无则 0）结算；MSG_WAITALL 在 Win 上被剥离（非阻塞 Winsock 拒绝该标志） |
| SIGPIPE | POSIX 下 send/sendto 始终带 MSG_NOSIGNAL（平台有定义时）；有 SO_NOSIGPIPE 的平台（macOS/FreeBSD）在建 socket 时设置该选项。向已关闭的对端写入以 `-EPIPE` reject，进程不会因 SIGPIPE 终止。两者都没有的平台行为同未设置时，可用 `os.signal(os.SIGPIPE, undefined)` 忽略 |
| getaddrinfo | 保存头指针，成功/失败两路径均 `freeaddrinfo(整链)`；hints 含 service/family/socktype/ai_flags；`node` 可为 `null`；错误返回 -EAI_*（已导出） |
| getnameinfo | 无 socket 上下文，`addr.family` 缺省时按地址文本推断（含 `:` 为 AF_INET6，否则 AF_INET） |
| errno 跨平台 | js_get_sockerrno：Win `-WSAGetLastError()`、POSIX `-errno`；socket 错误码以 BSD 名导出，Win 下取 Winsock 值（§4.2）；JS 用 `std.Error.E*` 常量比较（勿硬编码数值）。EAI_* 与 errno 共用数值空间，DNS 错误只能与 `os.EAI_*` 比较，不要用 `std.strerror` 解释。Win 上 `std.strerror` 对 Winsock 值（≥ WSABASEERR）用 FormatMessage 取系统文本，其余值交给 CRT |
| 缓冲区保活 | C 持 bufval/resolve/reject 引用（ref_count>0 作外部根）；resolve/reject 经 `js_call_settle` 调用（DupValue 后调用、free-after-call；promise 反应为异步 job，无同步用户码） |
| 信号/atomics | 双平台信号分发；atomics waker/port waker/resolver waker 统一接入就绪层 |
| 自然退出 | socket 操作链表非空或 resolver `outstanding>0`（`js_net_pending`）时事件循环不退出；线程 started 不参与判据；async DNS 完成后脚本可自然退出 |
| Win stdin waker | level-triggered：缓冲区有数据或 EOF 期间保持可读，`os.read(0)` 取空且未 EOF 时才清除信号（§3.1） |
| Win poll 兜底 | `WSAPoll` 返回 SOCKET_ERROR 时报一次错误、`Sleep(10)` 后返回；poll 集每轮重建，避免失败时空转 |
| sockopt 缓冲 | `getsockopt`/`setsockopt` 的 optval 为空（长度 0）时返回 `-EINVAL`（部分协议栈会静默忽略空缓冲） |
| Win stdin teardown | 控制台 wait 轮询 stop；`CancelSynchronousIo`+`CancelIoEx`+有界 join(250ms)，超时孤儿化保留状态，永不无限挂起 |
| 设计边界 | per-runtime 所有权（§3.4）；ArrayBuffer-only；组播选项用恰好选项大小的 ArrayBuffer（如 ip_mreq 8 字节）；并发规模见 §3.5 |
| 已知平台差异 | Win 上 UDP 数据报超出缓冲区返回 WSAEMSGSIZE，POSIX 上是截断成功；IPv6 链路本地地址不支持 scope_id（地址对象无 scope 字段）；Win 上 `setReadHandler` 只处理 fd 0，socket 一律用 recv/accept 等 promise API；Win stdin 辅助线程的缓冲区无上限（不消费 `os.read(0)` 时输入会持续累积） |

---

## 6. 实施步骤

> 底座=`master:quickjs-libc.c`；接口参考=pr-405 工作树。注释只述现行。每步 Read 复核 + 静态清单对应项。

- **Step 0 分支**：`git switch -c pr-405-onto-master master`。
- **Step 1 结构**：`USE_NETWORK` 默认值（includes 之前）；winsock 头（windows.h 前）+ `_WIN32_WINNT>=0x0600`，`ws2tcpip.h` 与 POSIX socket 头按开关包含；`MagicSocket` 枚举；`JSOSSockHandler`（intptr_t sockfd + poll_fd_index + flags + length/offset/bufval/sockaddr/resolve/reject）；注册表条目 `JSOSockHandle`；`JSThreadState` 加 os_sock_handlers/os_sock_handles/resolver。保留 master rw_func[2]/atomics/poll_fds。
- **Step 2 助手/errno**：`JS_ToSockaddrStruct`/`JS_ToSockaddrObj`（memset/family 缺省取 getsockname 或按地址文本推断/inet_pton/port≤65535/inet_ntop）；`js_get_sockerrno`；error_props 补全（§4.2）。
- **Step 3 注册表+生命周期+close**：注册表 add/remove/lookup；`free_sock_handler`（不关 fd）；`js_os_sock_cancel`（intptr_t，reject -ECANCELED）；`js_os_close` 查表区分 + 取消 pending + 超出 int 范围返回 -EBADF。
- **Step 4 统一 handle_socket_message**：`(ctx,sh)` 双平台；缓冲区重验（detach 或范围不再有效 → -EINVAL）；recv/send/recvfrom/sendto 传 sh->flags，send/sendto 补 MSG_NOSIGNAL，Win 剥离 MSG_WAITALL 并钳制 length；CONNECT getsockopt(SO_ERROR)；ACCEPT 经 `js_sock_setup` 设非阻塞并登记；`JS_SOCK_WOULDBLOCK` 早退；`js_call_settle` 结算。
- **Step 5 POSIX poll**：空判定加 `js_net_pending`；rw 后 port 前经 `js_net_add_poll_fds` 加 socket 操作与 resolver waker 的 pollfd；分发：socket → `js_net_poll_dispatch`，resolver waker → `js_net_poll_drain`。
- **Step 6 Win WSAPoll**：JSWaker 改 socketpair；动态 WSAPOLLFD 数组（socket/atomics/port/resolver/stdin waker）；按 revents 分发（socket→`js_net_poll_dispatch`，port→handle_posted_message 3参，atomics→js_waker_clear，resolver→`js_net_poll_drain`，stdin→rw_func[0]）；信号分发；min_delay；stdin 辅助线程 + `os.read(0)` buffer drain 与 waker 清除。
- **Step 7 API+funcs+常量**：§4.1 全部函数（intptr_t/JS_ToInt64/JS_NewInt64，socket()/accept() 登记注册表）；`js_sock_setup`（非阻塞 + SO_NOSIGPIPE）；getaddrinfo 整链释放 + ai_flags；recv_send 按长度规则表校验，未注册句柄、空 send 与 Win 上的 OOB recv 经 `js_promise_settled` 立即结算；显式 `undefined` 参数按缺省处理；全部 socket API 入口查注册表；connect 的 EINTR/EISCONN/EALREADY 处理；getnameinfo/gethostname/inet_ntop/inet_pton/socketpair（结果数组构造失败时注销并关闭一对句柄）；funcs 表按 length 注册；常量按 §4.2（平台守卫）。
- **Step 8 异步 DNS**：resolver 结构/线程/队列/waker（`js_resolver_start` 首次请求时创建全部资源）；getaddrinfoAsync/getnameinfoAsync；POSIX/Win 就绪层接 resolver waker。
- **Step 9 init/free**：init 加 sock 链表/注册表 + Win WSAStartup（失败 exit(1)）+ resolver 链表头与懒标记；free 加 handlers 取消+free、注册表关闭+free、resolver stop（join+清理+waker_close+销毁 mutex/cond）、Win WSACleanup（在 free(ts) 前）；保留 master atomics waker/poll_fds/port 解链；WSAStartup/Cleanup 对称。
- **Step 10 Makefile**：LIBS `else -lws2_32`；`CONFIG_NETWORK`（默认 y）→ `-DUSE_NETWORK=1`；test 目标在开启时加 `$(WINE) ./qjs$(EXE) tests/test_socket.js`（全平台）。
- **Step 11 d.ts/示例**：os.d.ts 完整集签名（ArrayBuffer-only，组播指引，长度规则与 `USE_NETWORK` 说明）；examples/http_*.js 适配（句柄 Int64 透明传递，可演示 getaddrinfoAsync）；d.ts↔C↔示例签名一致。
- **Step 12 测试**：tests/test_socket.js 覆盖 loopback TCP/UDP、IPv6 loopback、同 socket 并发多操作、getsockname/getpeername、get/setsockopt（含 level）、getaddrinfo 同步+异步（含 `null` node）、getnameinfo 同步+异步（含缺省 family 推断）、gethostname、inet_ntop/pton 往返、socketpair 双向、MSG_PEEK/WAITALL、MSG_OOB（POSIX 读到紧急字节，带内数据不阻塞同 socket 的其它操作，EOF 以 0 结算；Win 拒绝后事件循环保持健康）、组播冒烟（8 字节 ArrayBuffer join→loopback 收发→leave）、close 取消 pending（reject -ECANCELED）、连接被拒（-ECONNREFUSED）、向已关闭对端写入、负数句柄（-EBADF）、长度规则表、显式 `undefined` 参数、缓冲区缩小/detach（-EINVAL）、errno 与 EAI 常量导出、`std.strerror` 解释 socket 错误码；看门狗 setTimeout 兜底退出，正常完成后自然退出。

---

## 7. 验证

### 7.1 静态清单（逐项核对）
- [√] `#if USE_NETWORK/#endif` 全部配对；`USE_NETWORK=0` 时 POSIX 与 Win 均可编译，`os` 模块无 socket 导出，事件循环行为不变。
- [√] 无 `r_func`/`w_func` 残留；`JSOSRWHandler` 仍 rw_func[2]+poll_fd_index；`handle_posted_message` 全 3 参。
- [√] `atomics_async_waker` 在 init/free/POSIX poll/Win WSAPoll 均接入。
- [√] `JSOSSockHandler.sockfd` intptr_t + poll_fd_index + flags；全表 JS_ToInt64/JS_NewInt64；注册表登记/移除配对。
- [√] `handle_socket_message` 双平台统一 (ctx,sh)；无 WSAEventSelect/JSOSSockEvent/os_sock_events/event_update/netEvents 残留。
- [√] Win WSAPoll 动态数组、按 revents 分发、含信号/atomics/resolver/port/stdin waker、无无条件 stdin。
- [√] Win JSWaker=socketpair，signal/clear/close 正确，worker pipe waker 一致。
- [√] `#if _WIN32/#else/#endif` 配对；winsock 头在 windows.h 前；_WIN32_WINNT>=0x0600。
- [√] funcs length↔d.ts 一致；常量平台守卫正确。
- [√] §5 行为规格逐处 Read 复核（句柄/close/accept/connect/长度/SIGPIPE/getaddrinfo/getnameinfo/errno）。
- [√] 长度规则：提交时越界抛 RangeError、空 recv 抛 RangeError、空 send 立即完成；就绪时范围不再有效 → -EINVAL。
- [√] send/sendto 带 MSG_NOSIGNAL；`js_sock_setup` 在有 SO_NOSIGPIPE 的平台设置该选项。
- [√] 每个 socket API 入口查注册表，非本 runtime 存活 socket 的句柄返回 -EBADF（异步操作 reject）；`os.close` 对超出 int 范围的句柄返回 -EBADF。
- [√] MSG_OOB：POSIX 上 recv 等待 POLLPRI 并读到紧急字节；被带内数据/EOF 唤醒且无紧急数据时退避 20ms（掩码 0，poll 超时钳制），EOF 以 0、挂断/出错以 SO_ERROR 结算，不空转、不饿死同 socket 的其它操作；Win 上入口 reject -EOPNOTSUPP，poll 掩码不含 POLLPRI。
- [√] connect：EINTR 重试，EISCONN 视为已连接，EALREADY 与进行中同样等待可写。
- [√] `getsockopt`/`setsockopt` 空 optval 返回 -EINVAL。
- [√] resolver 线程只碰 C 数据；resolve/reject 仅主线程结算；资源在首次请求时创建，失败路径逐步回滚；free_handlers stop+join+清理在 WSACleanup/free(ts) 前。
- [√] 双平台 no-more-events 用 `js_net_pending`（socket 操作链表 + `resolver.outstanding`，非 started）；submit/drain 计数配对；async DNS 后脚本自然退出。
- [√] Win stdin 控制台 wait 轮询 stop + `CancelSynchronousIo`/`CancelIoEx` + 有界 join(250ms) + 超时孤儿化兜底。
- [√] Win stdin waker 在 `os.read(0)` 取空缓冲区且未 EOF 时清除（锁内），线程在锁外 signal。
- [√] WSAStartup/Cleanup 对称；ECANCELED 导出且 Win 有定义/回退。
- [√] Makefile LIBS else -lws2_32；CONFIG_NETWORK 控制 -DUSE_NETWORK 与 test_socket.js 是否运行。

### 7.2 CI（主要手段）
- POSIX：linux-asan/ubsan/msan 捕获内存问题；linux/macos/freebsd/cosmopolitan/qemu-alpine 多平台。
- Windows：mingw-windows(Wine)+windows-msys(原生) 跑 make test（含 test_socket.js）；验证 Wine WSAPoll，具体 quirk 针对性修复。
- 回归：test_worker.js（atomics waker+port+Win socketpair waker）、test_std.js(POSIX)、test_loop.js。
- `CONFIG_NETWORK=n` 目前不在 CI 中，需在本地编译验证（§7.3）。

### 7.3 完成标准
静态清单全 ✅；CI 双平台+sanitizer 全绿；test_socket.js 自动结束且断言通过；test_worker/test_std 无回归；`USE_NETWORK=1`/`0` × POSIX/Win 四种配置均可编译。

---

## 8. 执行顺序
Step 0 分支 → 1 结构 → 2 助手/errno → 3 注册表+close → 4 统一 handle_socket_message → 5 POSIX poll → 6 Win WSAPoll → 7 API+funcs+常量 → 8 异步 DNS → 9 init/free → 10 Makefile → 11 d.ts/示例 → 12 测试 → 7.1 静态复核 → 确认提交 → CI 验证。
