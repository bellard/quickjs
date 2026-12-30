import * as os from "os";
import * as std from "std";

function assert(actual, expected, message) {
    if (arguments.length == 1)
        expected = true;
    if (Object.is(actual, expected))
        return;
    throw Error("assertion failed: got |" + actual + "|" +
                ", expected |" + expected + "|" +
                (message ? " (" + message + ")" : ""));
}

function assert_throws(expected_error, func) {
    try {
        func();
    } catch (e) {
        if (!(e instanceof expected_error))
            throw Error("expected " + expected_error.name + ", got |" + e + "|");
        return;
    }
    throw Error("expected exception " + expected_error.name);
}

/* return the rejection value of 'promise' */
async function rejection(promise) {
    try {
        const v = await promise;
    } catch (e) {
        return e;
    }
    throw Error("expected a rejected promise");
}

const LOCALHOST = "127.0.0.1";
const bytes = (...a) => new Uint8Array(a).buffer;
let next_port = 20000 + Math.floor(Math.random() * 20000);

/* bind a socket of 'type' on a free port of 127.0.0.1 */
function bind_local(type = os.SOCK_STREAM) {
    for (;;) {
        const port = next_port++;
        const fd = os.socket(os.AF_INET, type);
        assert(fd >= 0, true, "socket");
        if (os.bind(fd, { addr: LOCALHOST, port }) == 0)
            return [fd, port];
        os.close(fd);
    }
}

/* return a connected TCP socket pair */
async function tcp_pair() {
    const [srv, port] = bind_local();
    assert(os.listen(srv), 0);
    const cli = os.socket(os.AF_INET, os.SOCK_STREAM);
    const connected = os.connect(cli, { addr: LOCALHOST, port });
    const [conn, addr] = await os.accept(srv);
    assert(await connected, 0);
    assert(addr.addr, LOCALHOST);
    assert(addr.family, os.AF_INET);
    return { srv, cli, conn, port, close() { [srv, cli, conn].forEach(os.close); } };
}

/* receive exactly 'n' bytes */
async function recv_all(fd, n) {
    const out = new Uint8Array(n);
    const chunk = new ArrayBuffer(65536);
    let got = 0;
    while (got < n) {
        const len = await os.recv(fd, chunk, Math.min(chunk.byteLength, n - got));
        if (len <= 0)
            break;
        out.set(new Uint8Array(chunk, 0, len), got);
        got += len;
    }
    return out.subarray(0, got);
}

/* send all the bytes of 'data' (send() may be partial) */
async function send_all(fd, data) {
    for (let off = 0; off < data.byteLength;)
        off += await os.send(fd, data.buffer.slice(data.byteOffset + off, data.byteOffset + data.byteLength));
}

/*----------------*/

async function test_getaddrinfo() {
    const res = os.getaddrinfo(LOCALHOST, { service: "80", socktype: os.SOCK_STREAM });
    assert(Array.isArray(res) && res.length > 0, true);
    assert(res[0].addr, LOCALHOST);
    assert(res[0].port, 80);
    assert(res[0].family, os.AF_INET);
    assert(res[0].socktype, os.SOCK_STREAM);
    /* numeric service */
    assert(os.getaddrinfo(LOCALHOST, { service: 8080 })[0].port, 8080);
    /* no hint */
    assert(os.getaddrinfo(LOCALHOST)[0].addr, LOCALHOST);
}

async function test_sockopt() {
    const fd = os.socket(os.AF_INET, os.SOCK_STREAM);
    assert(os.setsockopt(fd, os.SO_REUSEADDR, new Uint32Array([1]).buffer), 0);
    const val = new Uint32Array(1);
    assert(os.getsockopt(fd, os.SO_RCVBUF, val.buffer), 0);
    assert(val[0] > 0, true);
    assert(os.close(fd), 0);
}

async function test_tcp() {
    const p = await tcp_pair();
    assert(await os.send(p.cli, bytes(1, 2, 3)), 3);
    const buf = new Uint8Array(16);
    assert(await os.recv(p.conn, buf.buffer), 3);
    assert(buf.slice(0, 3).join(), "1,2,3");
    /* explicit length */
    assert(await os.send(p.conn, bytes(4, 5, 6, 7), 2), 2);
    assert(await os.recv(p.cli, buf.buffer, 1), 1);
    assert(buf[0], 4);
    assert(await os.recv(p.cli, buf.buffer), 1);
    assert(buf[0], 5);
    /* length larger than the buffer */
    assert_throws(RangeError, () => os.recv(p.cli, buf.buffer, 17));
    assert_throws(RangeError, () => os.send(p.cli, buf.buffer, 17));
    /* several sends in a row (FD_WRITE is edge-triggered on Windows) */
    for (let i = 0; i < 3; i++)
        assert(await os.send(p.cli, bytes(i)), 1);
    assert((await recv_all(p.conn, 3)).join(), "0,1,2");
    /* end of stream */
    assert(os.shutdown(p.cli, os.SHUT_WR), 0);
    assert(await os.recv(p.conn, buf.buffer), 0);
    p.close();
}

async function test_tcp_concurrent() {
    const p = await tcp_pair();
    /* recv and send pending at the same time on the same socket */
    const buf = new Uint8Array(16);
    const pending_recv = os.recv(p.conn, buf.buffer);
    assert(await os.send(p.conn, bytes(1, 2, 3)), 3);
    assert((await recv_all(p.cli, 3)).join(), "1,2,3");
    assert(await os.send(p.cli, bytes(9, 8)), 2);
    assert(await pending_recv, 2);
    assert(buf.slice(0, 2).join(), "9,8");
    p.close();
}

async function test_tcp_large() {
    const p = await tcp_pair();
    const size = 4 << 20; /* larger than the socket buffers */
    const data = new Uint8Array(size).map((_, i) => i * 7);
    const [, received] = await Promise.all([send_all(p.cli, data), recv_all(p.conn, size)]);
    assert(received.length, size);
    assert(received.every((v, i) => v == data[i]), true, "data integrity");
    p.close();
}

async function test_tcp_many() {
    const p = await tcp_pair();
    const buf = new ArrayBuffer(1);
    let total = 0;
    for (let i = 0; i < 1000; i++) {
        await os.send(p.cli, bytes(i & 255));
        total += await os.recv(p.conn, buf);
    }
    assert(total, 1000);
    p.close();
}

async function test_connect_refused() {
    const [fd, port] = bind_local(); /* bound but not listening */
    const cli = os.socket(os.AF_INET, os.SOCK_STREAM);
    const err = await rejection(os.connect(cli, { addr: LOCALHOST, port }));
    assert(typeof err == "number" && err < 0, true, "connect error " + err);
    os.close(cli);
    os.close(fd);
}

async function test_close_pending() {
    /* closing a socket must fail its pending operations instead of hanging */
    const [srv] = bind_local();
    assert(os.listen(srv), 0);
    const pending = os.accept(srv);
    assert(os.close(srv), 0);
    const err = await rejection(pending);
    assert(Array.isArray(err) && err[0] < 0, true, "accept error " + err);
}

async function test_udp() {
    const [a, port_a] = bind_local(os.SOCK_DGRAM);
    const [b, port_b] = bind_local(os.SOCK_DGRAM);
    assert(await os.sendto(a, { addr: LOCALHOST, port: port_b }, bytes(1, 2, 3)), 3);
    const buf = new Uint8Array(16);
    const [len, from] = await os.recvfrom(b, buf.buffer);
    assert(len, 3);
    assert(buf.slice(0, 3).join(), "1,2,3");
    assert(from.addr, LOCALHOST);
    assert(from.port, port_a);
    assert(from.family, os.AF_INET);
    os.close(a);
    os.close(b);
}

/*---------------- regression tests ----------------*/

async function test_detached_buffer() {
    /* the buffer of a pending operation must be looked up again when the
       operation completes (use after free otherwise) */
    const p = await tcp_pair();
    const buf = new ArrayBuffer(16);
    const pending = os.recv(p.conn, buf);
    buf.transfer();
    assert(await os.send(p.cli, bytes(1, 2, 3)), 3);
    assert((await rejection(pending)) < 0, true, "detached");

    const rbuf = new ArrayBuffer(16, { maxByteLength: 16 });
    const pending2 = os.recv(p.conn, rbuf);
    rbuf.resize(1);
    assert((await rejection(pending2)) < 0, true, "shrunk");
    /* the data is still available */
    assert((await recv_all(p.conn, 3)).join(), "1,2,3");
    p.close();
}

async function test_invalid_addr() {
    const fd = os.socket(os.AF_INET, os.SOCK_STREAM);
    assert_throws(TypeError, () => os.bind(fd, { addr: "not an address", port: 1 }));
    assert_throws(TypeError, () => os.bind(fd, { addr: LOCALHOST, port: 1, family: 12345 }));
    assert_throws(TypeError, () => os.connect(fd, { addr: "not an address", port: 1 }));
    assert_throws(TypeError, () => os.sendto(fd, { addr: "not an address", port: 1 }, bytes(1)));
    os.close(fd);
}

async function test_udp_connect() {
    /* connect() of a datagram socket completes immediately */
    const [a, port_a] = bind_local(os.SOCK_DGRAM);
    const b = os.socket(os.AF_INET, os.SOCK_DGRAM);
    assert(await os.connect(b, { addr: LOCALHOST, port: port_a }), 0);
    assert(await os.send(b, bytes(42)), 1);
    const buf = new Uint8Array(4);
    assert(await os.recv(a, buf.buffer), 1);
    assert(buf[0], 42);
    os.close(a);
    os.close(b);
}

async function test_ipv6() {
    /* the unused sockaddr_in6 fields must be zero */
    const srv = os.socket(os.AF_INET6, os.SOCK_STREAM);
    if (srv < 0)
        return "skipped (no IPv6)";
    let port, tries = 10;
    while (tries-- && os.bind(srv, { addr: "::1", port: port = next_port++, family: os.AF_INET6 }) != 0)
        continue;
    if (tries < 0) {
        os.close(srv);
        return "skipped (cannot bind ::1)";
    }
    assert(os.listen(srv), 0);
    const cli = os.socket(os.AF_INET6, os.SOCK_STREAM);
    const connected = os.connect(cli, { addr: "::1", port });
    const [conn, addr] = await os.accept(srv);
    assert(await connected, 0);
    assert(addr.addr, "::1");
    assert(addr.family, os.AF_INET6);
    [srv, cli, conn].forEach(os.close);
}

async function test_getaddrinfo_errors() {
    assert_throws(TypeError, () => os.getaddrinfo(123));
    assert_throws(TypeError, () => os.getaddrinfo(undefined));
    const err = os.getaddrinfo("nonexistent.invalid", { service: "80" });
    assert(typeof err == "number" && err < 0, true, "getaddrinfo error " + err);
    /* exception in the hint getters */
    assert_throws(RangeError, () => os.getaddrinfo(LOCALHOST, { get service() { throw new RangeError() } }));
}

async function test_close_reuse() {
    /* the pending operations of a closed socket must not run on a new
       socket which reuses its number */
    const [srv, port] = bind_local();
    assert(os.listen(srv), 0);
    const old_fd = os.socket(os.AF_INET, os.SOCK_STREAM);
    /* the promise is rejected by os.close() */
    const pending = rejection(os.recv(old_fd, new ArrayBuffer(16)));
    assert(os.close(old_fd), 0);
    const cli = os.socket(os.AF_INET, os.SOCK_STREAM); /* may reuse old_fd */
    const connected = os.connect(cli, { addr: LOCALHOST, port });
    const [conn] = await os.accept(srv);
    assert(await connected, 0);
    assert(await os.send(conn, bytes(1, 2, 3)), 3);
    assert((await pending) < 0, true, "pending recv of closed socket");
    assert((await recv_all(cli, 3)).join(), "1,2,3");
    [srv, cli, conn].forEach(os.close);
}

async function test_send_closed_peer() {
    /* must fail with EPIPE/ECONNRESET instead of raising SIGPIPE */
    const p = await tcp_pair();
    os.close(p.cli);
    const big = new ArrayBuffer(1 << 20);
    let ret = 0;
    for (let i = 0; i < 100 && ret >= 0; i++)
        ret = await os.send(p.conn, big).catch(e => e);
    assert(ret < 0, true, "send to a closed peer " + ret);
    os.close(p.srv);
    os.close(p.conn);
}

async function test_large_send_nonblocking() {
    /* the peer does not read: with a blocking socket (e.g. an accepted
       one), send() would block the event loop forever. On Unix the send
       completes partially, Windows may accept the whole buffer. */
    const p = await tcp_pair();
    const big = new ArrayBuffer(64 << 20);
    for (const fd of [p.conn, p.cli]) {
        const n = await os.send(fd, big);
        assert(n > 0 && n <= big.byteLength, true, "send " + n);
    }
    p.close();
}

async function test_socket_flags() {
    /* sockets are non-blocking and not inherited by child processes */
    if (os.platform != "linux")
        return "skipped (linux only)";
    const fd_flags = fd => {
        const f = std.popen("grep flags /proc/$PPID/fdinfo/" + fd, "r");
        const line = f.getline();
        f.close();
        return parseInt(line.split(/\s+/)[1], 8);
    };
    const O_NONBLOCK = 0o4000, O_CLOEXEC = 0o2000000;
    const p = await tcp_pair();
    for (const fd of [p.srv, p.cli, p.conn]) {
        const flags = fd_flags(fd);
        assert((flags & O_NONBLOCK) != 0, true, "O_NONBLOCK of " + fd);
        assert((flags & O_CLOEXEC) != 0, true, "O_CLOEXEC of " + fd);
    }
    p.close();
}

async function test_invalid_port() {
    const fd = os.socket(os.AF_INET, os.SOCK_DGRAM);
    assert_throws(RangeError, () => os.bind(fd, { addr: LOCALHOST, port: 65536 }));
    assert_throws(RangeError, () => os.bind(fd, { addr: LOCALHOST, port: -1 }));
    assert_throws(RangeError, () => os.sendto(fd, { addr: LOCALHOST, port: 70000 }, bytes(1)));
    os.close(fd);
}

async function test_getsockname() {
    /* port 0: the system chooses the port */
    const fd = os.socket(os.AF_INET, os.SOCK_STREAM);
    assert(os.bind(fd, { addr: LOCALHOST, port: 0 }), 0);
    const addr = os.getsockname(fd);
    assert(addr.addr, LOCALHOST);
    assert(addr.family, os.AF_INET);
    assert(addr.port > 0, true, "port " + addr.port);
    /* the address is usable */
    assert(os.listen(fd), 0);
    const cli = os.socket(os.AF_INET, os.SOCK_STREAM);
    const connected = os.connect(cli, addr);
    const [conn] = await os.accept(fd);
    assert(await connected, 0);
    assert(os.getsockname(cli).addr, LOCALHOST);
    [fd, cli, conn].forEach(os.close);
    /* not a socket */
    const bad = os.getsockname(-1);
    assert(typeof bad == "number" && bad < 0, true, "invalid socket " + bad);
}

/*----------------*/

const tests = [
    test_getaddrinfo, test_sockopt, test_tcp, test_tcp_concurrent,
    test_tcp_large, test_tcp_many, test_connect_refused, test_close_pending,
    test_udp,
    test_detached_buffer, test_invalid_addr, test_udp_connect, test_ipv6,
    test_getaddrinfo_errors, test_close_reuse, test_send_closed_peer,
    test_large_send_nonblocking, test_socket_flags, test_invalid_port,
    test_getsockname,
];
const watchdog = os.setTimeout(() => { print("timeout"); std.exit(1); }, 30000);
let failed = 0;
for (const test of tests) {
    try {
        const status = await test();
        if (status)
            print(test.name + ": " + status);
    } catch (e) {
        failed++;
        print(test.name + ": FAILED: " + e);
    }
}
os.clearTimeout(watchdog);
if (failed) {
    print(failed + " test(s) failed");
    std.exit(1);
}
