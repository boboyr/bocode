//! JNI surface for the Zig terminal core.
//!
//! Design notes (why this is faster than the classic termux.c implementation):
//!   * no fork(): the child is created with vfork + execve, i.e. the same
//!     CLONE_VM|CLONE_VFORK trick posix_spawn uses internally, so the kernel
//!     never copies the page tables of a multi-hundred-MB Java process.
//!   * descriptors are opened O_CLOEXEC, and the child wipes the rest with one
//!     close_range(2) syscall instead of a readdir("/proc/self/fd") loop.
//!   * argv/env are parsed once into fixed stack buffers: zero heap traffic per
//!     spawn (the old code did clearenv()+putenv() per variable).
//!   * the VT grid lives here as one flat allocation; the view pulls one
//!     int[] snapshot per frame instead of a callback per character.

const std = @import("std");
const vt = @import("vt.zig");

const c = @cImport({
    @cInclude("jni.h");
    @cInclude("unistd.h");
    @cInclude("sys/ioctl.h");
});

const allocator = std.heap.c_allocator;

extern fn grantpt(fd: c_int) c_int;
extern fn unlockpt(fd: c_int) c_int;
extern fn ptsname_r(fd: c_int, buf: [*]u8, buflen: usize) c_int;
extern fn vfork() c_int;

const TIOCSCTTY: u32 = 0x540E;
const TIOCSWINSZ: u32 = 0x5414;

const Env = *c.JNIEnv;

inline fn tbl(env: Env) *const c.struct_JNINativeInterface {
    return &env.*.*;
}

const WinSize = extern struct {
    ws_row: u16,
    ws_col: u16,
    ws_xpixel: u16,
    ws_ypixel: u16,
};

const Session = struct {
    term: *vt.Terminal,
    mutex: std.Thread.Mutex = .{},
    master: i32 = -1,
    pid: i32 = -1,
    status: i32 = -1,
    read_buf: [32768]u8 = undefined,
    resp_buf: [256]u8 = undefined,
};

fn sessionFrom(handle: c.jlong) ?*Session {
    if (handle == 0) return null;
    return @ptrFromInt(@as(usize, @intCast(handle)));
}

fn throwMsg(env: Env, msg: [*:0]const u8) void {
    const cls = tbl(env).FindClass.?(env, "java/lang/RuntimeException");
    if (cls != null) _ = tbl(env).ThrowNew.?(env, cls, msg);
}

fn exceptionPending(env: Env) bool {
    return tbl(env).ExceptionCheck.?(env) != 0;
}

// ---------------------------------------------------------------- lifecycle

export fn Java_com_boterm_lib_BotermNative_nativeCreate(env: Env, clazz: c.jclass, rows: c.jint, cols: c.jint) callconv(.C) c.jlong {
    _ = clazz;
    if (rows <= 0 or cols <= 0) {
        throwMsg(env, "invalid terminal size");
        return 0;
    }
    const term = vt.Terminal.create(allocator, @intCast(rows), @intCast(cols)) catch {
        throwMsg(env, "out of memory");
        return 0;
    };
    const session = allocator.create(Session) catch {
        term.destroy();
        throwMsg(env, "out of memory");
        return 0;
    };
    session.* = .{ .term = term };
    return @intCast(@intFromPtr(session));
}

export fn Java_com_boterm_lib_BotermNative_nativeDestroy(env: Env, clazz: c.jclass, handle: c.jlong) callconv(.C) void {
    _ = env;
    _ = clazz;
    const s = sessionFrom(handle) orelse return;
    if (s.master >= 0) {
        std.posix.close(s.master);
        s.master = -1;
    }
    if (s.pid > 0 and s.status < 0) {
        _ = std.posix.kill(@intCast(s.pid), std.posix.SIG.KILL) catch {};
        _ = std.posix.waitpid(@intCast(s.pid), 0);
    }
    s.term.destroy();
    allocator.destroy(s);
}

// -------------------------------------------------------------- spawn / pty

fn applyTermios(fd: std.posix.fd_t) void {
    var tios = std.posix.tcgetattr(fd) catch return;
    tios.iflag.IUTF8 = true;
    tios.iflag.IXON = false;
    tios.iflag.IXOFF = false;
    tios.iflag.ICRNL = true;
    tios.oflag.OPOST = true;
    tios.cc[@intFromEnum(std.posix.V.MIN)] = 1;
    tios.cc[@intFromEnum(std.posix.V.TIME)] = 0;
    std.posix.tcsetattr(fd, .NOW, tios) catch {};
}

fn setWinSize(fd: std.posix.fd_t, rows: u16, cols: u16) void {
    var ws = WinSize{ .ws_row = rows, .ws_col = cols, .ws_xpixel = cols * 8, .ws_ypixel = rows * 16 };
    _ = std.os.linux.ioctl(fd, TIOCSWINSZ, @intFromPtr(&ws));
}

/// Parses a '\n' separated blob into a NUL terminated vector in `buf`.
fn splitBlob(blob: []const u8, buf: []u8, ptrs: []?[*:0]const u8) usize {
    var n: usize = 0;
    var bi: usize = 0;
    var it = std.mem.splitScalar(u8, blob, '\n');
    while (it.next()) |item| {
        if (item.len == 0) continue;
        if (n + 1 >= ptrs.len or bi + item.len + 1 > buf.len) break;
        @memcpy(buf[bi .. bi + item.len], item);
        buf[bi + item.len] = 0;
        ptrs[n] = @ptrCast(buf[bi ..].ptr);
        n += 1;
        bi += item.len + 1;
    }
    ptrs[n] = null;
    return n;
}

fn closeFromChild(first: u32) void {
    // One syscall for all descriptors; only falls back on ancient kernels.
    const rc = std.os.linux.syscall3(.close_range, @intCast(first), std.math.maxInt(u32), 0);
    if (@as(isize, @bitCast(rc)) >= 0) return;
    var fd: u32 = first;
    while (fd < 1024) : (fd += 1) _ = std.os.linux.syscall1(.close, @intCast(fd));
}

fn childExec(slave: c_int, main_path: [*:0]const u8, argv: [*:null]const ?[*:0]const u8, envp: [*:null]const ?[*:0]const u8, cwd: [*:0]const u8) noreturn {
    _ = std.os.linux.syscall0(.setsid);
    _ = std.os.linux.ioctl(slave, TIOCSCTTY, 0);
    std.posix.dup2(slave, 0) catch {};
    std.posix.dup2(slave, 1) catch {};
    std.posix.dup2(slave, 2) catch {};
    closeFromChild(3);
    std.posix.chdirZ(cwd) catch {};
    _ = std.posix.execveZ(main_path, argv, envp) catch {};
    std.os.linux.exit_group(127);
}

export fn Java_com_boterm_lib_BotermNative_nativeSpawn(
    env: Env,
    clazz: c.jclass,
    handle: c.jlong,
    shell: c.jstring,
    cwd: c.jstring,
    argv_blob: c.jstring,
    env_blob: c.jstring,
    rows: c.jint,
    cols: c.jint,
) callconv(.C) c.jint {
    _ = clazz;
    const s = sessionFrom(handle) orelse return -1;
    if (s.master >= 0) return -2;

    const shell_c = tbl(env).GetStringUTFChars.?(env, shell, null);
    if (shell_c == null) return -3;
    defer _ = tbl(env).ReleaseStringUTFChars.?(env, shell, shell_c);
    const cwd_c = tbl(env).GetStringUTFChars.?(env, cwd, null);
    if (cwd_c == null) return -3;
    defer _ = tbl(env).ReleaseStringUTFChars.?(env, cwd, cwd_c);
    const argv_c = tbl(env).GetStringUTFChars.?(env, argv_blob, null);
    if (argv_c == null) return -3;
    defer _ = tbl(env).ReleaseStringUTFChars.?(env, argv_blob, argv_c);
    const envp_c = tbl(env).GetStringUTFChars.?(env, env_blob, null);
    if (envp_c == null) return -3;
    defer _ = tbl(env).ReleaseStringUTFChars.?(env, env_blob, envp_c);

    // Fixed, reusable scratch: no allocator traffic on the hot path.
    var argv_buf: [2048]u8 = undefined;
    var envp_buf: [4096]u8 = undefined;
    var argv_ptrs: [32]?[*:0]const u8 = undefined;
    var envp_ptrs: [64]?[*:0]const u8 = undefined;

    const argv_slice = std.mem.span(argv_c);
    const envp_slice = std.mem.span(envp_c);
    _ = splitBlob(argv_slice, &argv_buf, &argv_ptrs);
    _ = splitBlob(envp_slice, &envp_buf, &envp_ptrs);
    const argv_z: [*:null]const ?[*:0]const u8 = @ptrCast(&argv_ptrs);
    const envp_z: [*:null]const ?[*:0]const u8 = @ptrCast(&envp_ptrs);

    const master = std.posix.open("/dev/ptmx", .{ .ACCMODE = .RDWR, .NOCTTY = true, .CLOEXEC = true }, 0) catch {
        throwMsg(env, "cannot open /dev/ptmx");
        return -4;
    };
    var slave_path: [64]u8 = undefined;
    if (grantpt(master) != 0 or unlockpt(master) != 0 or ptsname_r(master, &slave_path, slave_path.len) != 0) {
        std.posix.close(master);
        throwMsg(env, "cannot grant/unlock pty");
        return -5;
    }
    const slave_path_z: [*:0]const u8 = @ptrCast(&slave_path);
    applyTermios(master);
    setWinSize(master, @intCast(@max(rows, 1)), @intCast(@max(cols, 1)));

    const slave = std.posix.openZ(slave_path_z, .{ .ACCMODE = .RDWR, .NOCTTY = true }, 0) catch {
        std.posix.close(master);
        throwMsg(env, "cannot open pty slave");
        return -6;
    };

    const cwd_z: [*:0]const u8 = @ptrCast(cwd_c);
    const shell_z: [*:0]const u8 = @ptrCast(shell_c);

    // vfork: the parent thread sleeps, the child shares the address space and
    // goes straight to execve. No page-table copy, no mm_struct duplication.
    const pid = vfork();
    if (pid < 0) {
        std.posix.close(slave);
        std.posix.close(master);
        throwMsg(env, "vfork failed");
        return -7;
    }
    if (pid == 0) {
        childExec(slave, shell_z, argv_z, envp_z, cwd_z);
    }

    std.posix.close(slave);
    s.master = master;
    s.pid = pid;
    s.status = -1;
    return 0;
}

// ---------------------------------------------------------------- io paths

export fn Java_com_boterm_lib_BotermNative_nativeRead(env: Env, clazz: c.jclass, handle: c.jlong) callconv(.C) c.jint {
    _ = env;
    _ = clazz;
    const s = sessionFrom(handle) orelse return -1;
    if (s.master < 0) return -1;

    const n = std.posix.read(s.master, &s.read_buf) catch |err| {
        if (err == error.WouldBlock) return 0;
        // EIO means every slave fd is gone: the shell is done.
        s.mutex.lock();
        defer s.mutex.unlock();
        reapLocked(s);
        return -1;
    };
    if (n == 0) {
        s.mutex.lock();
        defer s.mutex.unlock();
        reapLocked(s);
        return -1;
    }

    s.mutex.lock();
    defer s.mutex.unlock();
    s.term.feed(s.read_buf[0..n]);
    const resp = s.term.takeResponses(&s.resp_buf);
    if (resp.len > 0) _ = std.posix.write(s.master, resp) catch 0;
    return @intCast(n);
}

fn reapLocked(s: *Session) void {
    if (s.pid > 0 and s.status < 0) {
        const res = std.posix.waitpid(@intCast(s.pid), 0);
        s.status = @intCast(@as(u32, @bitCast(res.status)));
    }
}

export fn Java_com_boterm_lib_BotermNative_nativeWrite(
    env: Env,
    clazz: c.jclass,
    handle: c.jlong,
    data: c.jbyteArray,
    offset: c.jint,
    count: c.jint,
) callconv(.C) c.jint {
    _ = clazz;
    const s = sessionFrom(handle) orelse return -1;
    if (s.master < 0 or count <= 0) return -1;

    var buf: [4096]u8 = undefined;
    const len: usize = @min(@as(usize, @intCast(count)), buf.len);
    tbl(env).GetByteArrayRegion.?(env, data, offset, @intCast(len), @ptrCast(&buf));
    if (exceptionPending(env)) return -1;

    var written: usize = 0;
    while (written < len) {
        const n = std.posix.write(s.master, buf[written..len]) catch |err| {
            if (err == error.WouldBlock) continue;
            return -1;
        };
        if (n == 0) break;
        written += n;
    }
    return @intCast(written);
}

export fn Java_com_boterm_lib_BotermNative_nativeResize(
    env: Env,
    clazz: c.jclass,
    handle: c.jlong,
    rows: c.jint,
    cols: c.jint,
) callconv(.C) void {
    _ = env;
    _ = clazz;
    const s = sessionFrom(handle) orelse return;
    if (rows <= 0 or cols <= 0) return;
    s.mutex.lock();
    s.term.resize(@intCast(rows), @intCast(cols)) catch {};
    s.mutex.unlock();
    if (s.master >= 0) setWinSize(s.master, @intCast(rows), @intCast(cols));
    if (s.pid > 0) _ = std.posix.kill(@intCast(s.pid), std.posix.SIG.WINCH) catch {};
}

export fn Java_com_boterm_lib_BotermNative_nativeVersion(env: Env, clazz: c.jclass, handle: c.jlong) callconv(.C) c.jlong {
    _ = env;
    _ = clazz;
    const s = sessionFrom(handle) orelse return 0;
    s.mutex.lock();
    defer s.mutex.unlock();
    return @intCast(s.term.version);
}

export fn Java_com_boterm_lib_BotermNative_nativeSnapshot(
    env: Env,
    clazz: c.jclass,
    handle: c.jlong,
    dst: c.jintArray,
) callconv(.C) c.jint {
    _ = clazz;
    const s = sessionFrom(handle) orelse return 0;
    const len = tbl(env).GetArrayLength.?(env, dst);
    if (len <= 0) return 0;

    s.mutex.lock();
    defer s.mutex.unlock();
    const cells = tbl(env).GetIntArrayElements.?(env, dst, null);
    if (cells == null) return 0;
    defer _ = tbl(env).ReleaseIntArrayElements.?(env, dst, cells, 0);
    const words: [*]u32 = @ptrCast(cells);
    const n = s.term.snapshot(words[0..@intCast(len)]);
    return @intCast(n);
}

export fn Java_com_boterm_lib_BotermNative_nativeCursor(env: Env, clazz: c.jclass, handle: c.jlong) callconv(.C) c.jint {
    _ = env;
    _ = clazz;
    const s = sessionFrom(handle) orelse return 0;
    s.mutex.lock();
    defer s.mutex.unlock();
    return @intCast(s.term.cursorWord());
}

// ---------------------------------------------------------------- scrollback

/// 正数 = 往历史翻（更早）。返回夹紧后的偏移（0 = 贴着最新输出）。
export fn Java_com_boterm_lib_BotermNative_nativeScroll(env: Env, clazz: c.jclass, handle: c.jlong, delta: c.jint) callconv(.C) c.jint {
    _ = env;
    _ = clazz;
    const s = sessionFrom(handle) orelse return 0;
    s.mutex.lock();
    defer s.mutex.unlock();
    return @intCast(s.term.scrollBy(delta));
}

export fn Java_com_boterm_lib_BotermNative_nativeScrollOffset(env: Env, clazz: c.jclass, handle: c.jlong) callconv(.C) c.jint {
    _ = env;
    _ = clazz;
    const s = sessionFrom(handle) orelse return 0;
    s.mutex.lock();
    defer s.mutex.unlock();
    return @intCast(s.term.scrollOffset());
}

export fn Java_com_boterm_lib_BotermNative_nativeHistoryCount(env: Env, clazz: c.jclass, handle: c.jlong) callconv(.C) c.jint {
    _ = env;
    _ = clazz;
    const s = sessionFrom(handle) orelse return 0;
    s.mutex.lock();
    defer s.mutex.unlock();
    return @intCast(s.term.historyCount());
}

/// 绝对行区间 [start, end] 的纯文本（UTF-8）。行号 0 = 回滚缓冲里最老的一行。
export fn Java_com_boterm_lib_BotermNative_nativeText(
    env: Env,
    clazz: c.jclass,
    handle: c.jlong,
    start: c.jint,
    end: c.jint,
) callconv(.C) c.jbyteArray {
    _ = clazz;
    const s = sessionFrom(handle) orelse return null;
    if (end < start) return null;

    var list = std.ArrayList(u8).init(allocator);
    defer list.deinit();

    s.mutex.lock();
    defer s.mutex.unlock();
    const total: i64 = @intCast(s.term.totalLines());
    var from: i64 = @intCast(start);
    var to: i64 = @intCast(end);
    if (from < 0) from = 0;
    if (to > total - 1) to = total - 1;
    var line = from;
    while (line <= to) : (line += 1) {
        if (line != from) list.append('\n') catch break;
        s.term.lineText(line, &list) catch break;
    }
    // 尾部空行不复制（复制整屏时尾巴上全是空白行）。
    while (list.items.len > 0 and list.items[list.items.len - 1] == '\n') _ = list.pop();
    if (list.items.len == 0) return null;

    const arr = tbl(env).NewByteArray.?(env, @intCast(list.items.len));
    if (arr == null) return null;
    tbl(env).SetByteArrayRegion.?(env, arr, 0, @intCast(list.items.len), @ptrCast(list.items.ptr));
    return arr;
}

export fn Java_com_boterm_lib_BotermNative_nativePrint(
    env: Env,
    clazz: c.jclass,
    handle: c.jlong,
    text: c.jstring,
) callconv(.C) void {
    _ = clazz;
    const s = sessionFrom(handle) orelse return;
    const str = tbl(env).GetStringUTFChars.?(env, text, null);
    if (str == null) return;
    defer _ = tbl(env).ReleaseStringUTFChars.?(env, text, str);
    s.mutex.lock();
    defer s.mutex.unlock();
    s.term.feed(std.mem.span(str));
}

export fn Java_com_boterm_lib_BotermNative_nativeKill(env: Env, clazz: c.jclass, handle: c.jlong) callconv(.C) void {
    _ = env;
    _ = clazz;
    const s = sessionFrom(handle) orelse return;
    if (s.pid > 0) {
        _ = std.posix.kill(-@as(i32, s.pid), std.posix.SIG.HUP) catch {};
    }
}

export fn Java_com_boterm_lib_BotermNative_nativeExitStatus(env: Env, clazz: c.jclass, handle: c.jlong) callconv(.C) c.jint {
    _ = env;
    _ = clazz;
    const s = sessionFrom(handle) orelse return -1;
    s.mutex.lock();
    defer s.mutex.unlock();
    return s.status;
}

export fn Java_com_boterm_lib_BotermNative_nativePid(env: Env, clazz: c.jclass, handle: c.jlong) callconv(.C) c.jint {
    _ = env;
    _ = clazz;
    const s = sessionFrom(handle) orelse return -1;
    return s.pid;
}

// ------------------------------------------------------------- micro bench
//
// Exposed so the demo can print a real apples-to-apples comparison on the
// device: vfork+execve vs fork+execve, close_range vs a close() loop.

const true_path: [:0]const u8 = "/system/bin/true";
const true_argv = [_:null]?[*:0]const u8{ "true", null };
const empty_envp = [_:null]?[*:0]const u8{null};

/// Pure syscall child body: nothing here may allocate, lock or touch libc
/// state, because the address space is still shared with the parent.
fn execTrue() noreturn {
    _ = std.os.linux.syscall3(.execve, @intFromPtr(true_path.ptr), @intFromPtr(&true_argv), @intFromPtr(&empty_envp));
    std.os.linux.exit_group(127);
}

fn spawnVfork() i32 {
    const pid = vfork();
    if (pid == 0) execTrue();
    return pid;
}

fn waitPidRaw(pid: i32) void {
    var status: i32 = 0;
    _ = std.os.linux.syscall4(.wait4, @intCast(pid), @intFromPtr(&status), 0, 0);
}

fn spawnFork(close_mode: u8) i32 {
    const pid = std.posix.fork() catch return -1;
    if (pid == 0) {
        if (close_mode == 0) {
            var fd: u32 = 3;
            while (fd < 1024) : (fd += 1) _ = std.os.linux.syscall1(.close, @intCast(fd));
        } else {
            _ = std.os.linux.syscall3(.close_range, 3, std.math.maxInt(u32), 0);
        }
        execTrue();
    }
    return pid;
}

export fn Java_com_boterm_lib_BotermNative_nativeBench(env: Env, clazz: c.jclass, mode: c.jint, iterations: c.jint) callconv(.C) c.jlong {
    _ = env;
    _ = clazz;
    const iters: usize = @intCast(@max(@min(iterations, 500), 1));
    var timer = std.time.Timer.start() catch return -1;

    switch (mode) {
        0, 1, 2 => {
            var pids: [512]i32 = undefined;
            var npid: usize = 0;
            var i: usize = 0;
            while (i < iters) : (i += 1) {
                const pid = switch (mode) {
                    0 => spawnVfork(),
                    1 => spawnFork(0),
                    else => spawnFork(1),
                };
                if (pid <= 0) break;
                if (npid < pids.len) {
                    pids[npid] = pid;
                    npid += 1;
                }
            }
            // Drain the children outside the measured window, one explicit pid
            // at a time: wait(-1) can block forever if the runtime already
            // reaped something behind our back.
            const elapsed = timer.lap();
            for (pids[0..npid]) |pid| waitPidRaw(pid);
            return @intCast(elapsed);
        },
        3, 4 => {
            var fds: [240]std.posix.fd_t = undefined;
            var i: usize = 0;
            while (i < fds.len) : (i += 1) {
                fds[i] = std.posix.open("/dev/null", .{ .ACCMODE = .RDWR }, 0) catch 0;
            }
            const start = timer.read();
            if (mode == 3) {
                i = 0;
                while (i < fds.len) : (i += 1) {
                    if (fds[i] > 0) std.posix.close(fds[i]);
                }
            } else {
                // Only the range we just opened: closing to ~0 would take the
                // binder fd and the pty with it.
                var lo: std.posix.fd_t = std.math.maxInt(i32);
                var hi: std.posix.fd_t = 0;
                i = 0;
                while (i < fds.len) : (i += 1) {
                    if (fds[i] > 0) {
                        if (fds[i] < lo) lo = fds[i];
                        if (fds[i] > hi) hi = fds[i];
                    }
                }
                _ = std.os.linux.syscall3(.close_range, @intCast(lo), @intCast(hi + 1), 0);
            }
            return @intCast(timer.read() - start);
        },
        else => return -1,
    }
}

export fn Java_com_boterm_lib_BotermNative_nativeSelfTest(env: Env, clazz: c.jclass) callconv(.C) c.jint {
    _ = clazz;
    _ = env;
    return 0x5a17;
}
