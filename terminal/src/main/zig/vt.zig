//! A compact VT100/xterm screen model.
//!
//! Everything (grid, pen, scroll region, parser) lives in one flat allocation so
//! feeding output never allocates.  The Android view only pulls a raw snapshot
//! of the visible grid and paints it, which keeps the JNI surface tiny.

const std = @import("std");

pub const ATTR_BOLD: u32 = 1 << 0;
pub const ATTR_DIM: u32 = 1 << 1;
pub const ATTR_ITALIC: u32 = 1 << 2;
pub const ATTR_UNDERLINE: u32 = 1 << 3;
pub const ATTR_BLINK: u32 = 1 << 4;
pub const ATTR_REVERSE: u32 = 1 << 5;
pub const ATTR_STRIKE: u32 = 1 << 6;
pub const ATTR_HIDDEN: u32 = 1 << 7;

/// High bit set in a colour word means "use the theme default".
pub const COLOR_DEFAULT: u32 = 0x0100_0000;

pub const Cell = extern struct {
    cp: u32,
    fg: u32,
    bg: u32,
    attr: u32,
};

pub const blank_cell = Cell{ .cp = ' ', .fg = COLOR_DEFAULT, .bg = COLOR_DEFAULT, .attr = 0 };

const palette = [16]u32{
    0x000000, 0xcd3131, 0x0dbc79, 0xe5e510,
    0x2472c8, 0xbc3fbc, 0x11a8cd, 0xe5e5e5,
    0x666666, 0xf14c4c, 0x23d18b, 0xf5f543,
    0x3b8eea, 0xd670d6, 0x29b8db, 0xffffff,
};

const State = enum { ground, esc, csi, osc, osc_esc, charset };

/// 默认回滚行数。Termux 也是 2000；80 列下约 2.5 MB。
pub const HISTORY_LINES: u32 = 2000;

pub const Terminal = struct {
    alloc: std.mem.Allocator,
    rows: u16,
    cols: u16,
    cells: []Cell,
    alt_cells: ?[]Cell = null,
    using_alt: bool = false,

    /// 回滚缓冲：定宽环形数组（每行 cols 个 Cell），hist_count 是有效行数，
    /// hist_head 是最老一行在环里的下标。offset 是从底部往上翻了多少行。
    hist: []Cell = &.{},
    hist_cap: u32 = 0,
    hist_head: u32 = 0,
    hist_count: u32 = 0,
    offset: u32 = 0,

    cur_row: u16 = 0,
    cur_col: u16 = 0,
    saved_row: u16 = 0,
    saved_col: u16 = 0,
    scroll_top: u16 = 0,
    scroll_bot: u16 = 0,

    pen_fg: u32 = COLOR_DEFAULT,
    pen_bg: u32 = COLOR_DEFAULT,
    pen_attr: u32 = 0,

    autowrap: bool = true,
    insert_mode: bool = false,
    cursor_visible: bool = true,
    origin_mode: bool = false,
    bracketed_paste: bool = false,
    wrap_pending: bool = false,

    dirty: bool = true,
    version: u64 = 0,

    state: State = .ground,
    params: [16]i32 = undefined,
    nparam: u8 = 0,
    cur_param: i32 = 0,
    has_cur: bool = false,
    private: u8 = 0,

    utf8_buf: [4]u8 = undefined,
    utf8_len: u8 = 0,
    utf8_need: u8 = 0,

    responses: [128]u8 = undefined,
    resp_len: usize = 0,

    pub fn create(alloc: std.mem.Allocator, rows_in: u16, cols_in: u16) !*Terminal {
        const rows = @max(rows_in, 1);
        const cols = @max(cols_in, 1);
        const self = try alloc.create(Terminal);
        errdefer alloc.destroy(self);
        const cells = try alloc.alloc(Cell, @as(usize, rows) * cols);
        const hist = allocHist(alloc, cols);
        self.* = Terminal{
            .alloc = alloc,
            .rows = rows,
            .cols = cols,
            .cells = cells,
            .hist = hist.cells,
            .hist_cap = hist.cap,
            .scroll_bot = rows - 1,
        };
        @memset(self.cells, blank_cell);
        return self;
    }

    /// 回滚缓冲是「锦上添花」：分配失败就退化成没有 scrollback，绝不拖垮会话。
    const HistAlloc = struct { cells: []Cell, cap: u32 };

    fn allocHist(alloc: std.mem.Allocator, cols: u16) HistAlloc {
        const cap: u32 = HISTORY_LINES;
        const cells = alloc.alloc(Cell, @as(usize, cap) * cols) catch {
            return .{ .cells = &.{}, .cap = 0 };
        };
        return .{ .cells = cells, .cap = cap };
    }

    pub fn destroy(self: *Terminal) void {
        if (self.alt_cells) |a| self.alloc.free(a);
        if (self.hist.len > 0) self.alloc.free(self.hist);
        self.alloc.free(self.cells);
        self.alloc.destroy(self);
    }

    pub fn resize(self: *Terminal, rows_in: u16, cols_in: u16) !void {
        const rows = @max(rows_in, 1);
        const cols = @max(cols_in, 1);
        if (rows == self.rows and cols == self.cols) return;

        // 只是行数变了（软键盘弹出/收起）：走 resizeRows 的锚定逻辑。
        // 之前按顶对齐直接裁掉底部，会把提示符和光标所在行一起裁没，
        // 表现就是「键盘弹出来只剩上面一半、按回车才恢复」。
        if (cols == self.cols and !self.using_alt) {
            try self.resizeRows(rows);
            return;
        }

        const new_cells = try self.alloc.alloc(Cell, @as(usize, rows) * cols);
        @memset(new_cells, blank_cell);
        const copy_rows = @min(rows, self.rows);
        const copy_cols = @min(cols, self.cols);
        var r: u16 = 0;
        while (r < copy_rows) : (r += 1) {
            const src_off = @as(usize, r) * self.cols;
            const dst_off = @as(usize, r) * cols;
            @memcpy(new_cells[dst_off .. dst_off + copy_cols], self.cells[src_off .. src_off + copy_cols]);
        }
        self.alloc.free(self.cells);
        self.cells = new_cells;

        // 列数变了就没法原地重排历史行（真正的 reflow 要重放整个流），直接丢弃；
        // 只改行数（软键盘弹出/收起）时历史照留。
        if (cols != self.cols) {
            self.hist_count = 0;
            self.hist_head = 0;
            self.offset = 0;
            if (self.hist.len > 0) self.alloc.free(self.hist);
            const hist = allocHist(self.alloc, cols);
            self.hist = hist.cells;
            self.hist_cap = hist.cap;
        }

        if (self.alt_cells) |a| {
            self.alloc.free(a);
            self.alt_cells = null;
            self.using_alt = false;
        }

        self.rows = rows;
        self.cols = cols;
        self.scroll_top = 0;
        self.scroll_bot = rows - 1;
        if (self.cur_row >= rows) self.cur_row = rows - 1;
        if (self.cur_col >= cols) self.cur_col = cols - 1;
        if (self.offset > self.hist_count) self.offset = self.hist_count;
        self.wrap_pending = false;
        self.dirty = true;
        self.version +%= 1;
    }

    /// 只改行数（软键盘弹出/收起）。以「不丢内容」为原则：
    ///   - 变高（收起键盘）：顶对齐。已有行原地不动，新行加在底部。
    ///     以前只要光标贴底就整屏下移 + 从历史补顶部，结果收起键盘后内容被推到
    ///     屏幕下半截、上方空一大块（用户截图里的「终端上方空白」）。
    ///   - 变矮且光标还在可见范围内：顶对齐，裁掉底部行，非空行进历史。
    ///   - 变矮且光标会被裁掉（正常 shell 提示符）：向上滚，把被裁的顶部行进历史，
    ///     光标贴到最后一行，键盘弹出来时提示符仍然看得见。
    fn resizeRows(self: *Terminal, rows: u16) !void {
        const old_rows = self.rows;
        const cols = self.cols;
        if (rows == old_rows) return;

        const bottom_anchored = rows < old_rows and self.cur_row >= rows;
        const new_cur: u16 = if (bottom_anchored)
            rows - 1
        else
            @min(self.cur_row, rows - 1);
        const shift: i32 = @as(i32, new_cur) - @as(i32, self.cur_row);

        const new_cells = try self.alloc.alloc(Cell, @as(usize, rows) * cols);
        @memset(new_cells, blank_cell);

        // shift <= 0：内容上移（或原地不动），顶部被裁掉的 cut 行推入历史。
        const cut: u16 = @intCast(-@min(shift, 0));
        var r: u16 = 0;
        while (r < cut) : (r += 1) {
            if (!self.rowIsBlank(r)) self.pushHistoryRow(r);
        }
        var src: u16 = cut;
        while (src < old_rows) : (src += 1) {
            const nr = @as(i32, src) + shift;
            if (nr >= rows) break;
            const s = @as(usize, src) * cols;
            const d = @as(usize, @intCast(nr)) * cols;
            @memcpy(new_cells[d .. d + cols], self.cells[s .. s + cols]);
        }
        // 顶对齐变矮时底部那几行被裁掉，非空的话推进历史以便回滚。
        // 空行不推：否则反复开关键盘会往回滚缓冲里塞一堆空行。
        if (shift == 0 and rows < old_rows) {
            var r2: u16 = rows;
            while (r2 < old_rows) : (r2 += 1) {
                if (!self.rowIsBlank(r2)) self.pushHistoryRow(r2);
            }
        }

        self.alloc.free(self.cells);
        self.cells = new_cells;
        self.rows = rows;
        self.scroll_top = 0;
        self.scroll_bot = rows - 1;
        self.cur_row = new_cur;
        if (self.cur_col >= cols) self.cur_col = cols - 1;
        if (self.offset > self.hist_count) self.offset = self.hist_count;
        self.wrap_pending = false;
        self.dirty = true;
        self.version +%= 1;
    }

    // ------------------------------------------------------------- scrollback

    fn histRow(self: *const Terminal, i: u32) []Cell {
        const slot = (self.hist_head + i) % self.hist_cap;
        const base = @as(usize, slot) * self.cols;
        return self.hist[base .. base + self.cols];
    }

    /// 把当前屏幕第 row 行存进历史。offset>0 时同步 +1，让用户正在看的内容
    /// 停在原地（否则新输出会把视线往上推走）。
    /// 某一屏行是否整行空白（只用于 resize 时决定要不要进历史）。
    fn rowIsBlank(self: *const Terminal, row: u16) bool {
        if (row >= self.rows) return true;
        const base = @as(usize, row) * self.cols;
        var c: u16 = 0;
        while (c < self.cols) : (c += 1) {
            const cell = self.cells[base + c];
            if (cell.cp != ' ') return false;
        }
        return true;
    }

    fn pushHistoryRow(self: *Terminal, row: u16) void {
        if (self.hist_cap == 0) return;
        const base = @as(usize, row) * self.cols;
        const src = self.cells[base .. base + self.cols];
        if (self.hist_count < self.hist_cap) {
            const slot = (self.hist_head + self.hist_count) % self.hist_cap;
            const dst = @as(usize, slot) * self.cols;
            @memcpy(self.hist[dst .. dst + self.cols], src);
            self.hist_count += 1;
        } else {
            const dst = @as(usize, self.hist_head) * self.cols;
            @memcpy(self.hist[dst .. dst + self.cols], src);
            self.hist_head = (self.hist_head + 1) % self.hist_cap;
        }
        if (self.offset > 0) {
            self.offset = @min(self.offset + 1, self.hist_count);
        }
    }

    /// 历史行数（不含当前屏幕）。
    pub fn historyCount(self: *const Terminal) u32 {
        return self.hist_count;
    }

    pub fn totalLines(self: *const Terminal) u32 {
        return self.hist_count + @as(u32, self.rows);
    }

    pub fn scrollOffset(self: *const Terminal) u32 {
        return if (self.using_alt) 0 else self.offset;
    }

    /// delta>0 = 往历史方向翻（更早的行）。返回夹紧后的偏移。
    pub fn scrollBy(self: *Terminal, delta: i32) u32 {
        if (self.using_alt) {
            self.offset = 0;
            return 0;
        }
        var value: i64 = @as(i64, self.offset) + delta;
        if (value < 0) value = 0;
        if (value > @as(i64, self.hist_count)) value = self.hist_count;
        self.offset = @intCast(value);
        // 偏移变了画面就得重拉，版本号也推一格。
        self.version +%= 1;
        self.dirty = true;
        return self.offset;
    }

    // ---------------------------------------------------------------- screen

    inline fn idx(self: *const Terminal, row: u16, col: u16) usize {
        return @as(usize, row) * self.cols + col;
    }

    fn blankCell(self: *const Terminal) Cell {
        return Cell{ .cp = ' ', .fg = self.pen_fg, .bg = self.pen_bg, .attr = 0 };
    }

    fn eraseCells(self: *Terminal, row: u16, from: u16, to: u16) void {
        const b = self.blankCell();
        var c = from;
        while (c < to and c < self.cols) : (c += 1) {
            self.cells[self.idx(row, c)] = b;
        }
    }

    fn scrollUp(self: *Terminal, n_in: u16) void {
        const n = @min(@max(n_in, 1), self.scroll_bot - self.scroll_top + 1);
        const top = self.scroll_top;
        const bot = self.scroll_bot;
        const stride = self.cols;
        // 只有「整屏滚动」才是真正的输出流：把顶上去的行收进回滚缓冲。
        // 局部滚动（vim/htop 的滚动区）和备用屏（less/vim 的界面）不算历史。
        if (!self.using_alt and top == 0 and bot == self.rows - 1) {
            var k: u16 = 0;
            while (k < n) : (k += 1) self.pushHistoryRow(k);
        }
        const base = @as(usize, top) * stride;
        // Inclusive row count: bot - top + 1 rows live in the region.
        const total = (@as(usize, bot - top) + 1) * stride;
        const shift = @as(usize, n) * stride;
        if (shift < total) {
            std.mem.copyForwards(Cell, self.cells[base .. base + (total - shift)], self.cells[base + shift .. base + total]);
        }
        // Clear the vacated rows at the bottom.
        var r: u16 = bot + 1 - n;
        while (r <= bot) : (r += 1) self.eraseCells(r, 0, self.cols);
    }

    fn scrollDown(self: *Terminal, n_in: u16) void {
        const n = @min(@max(n_in, 1), self.scroll_bot - self.scroll_top + 1);
        const top = self.scroll_top;
        const bot = self.scroll_bot;
        const stride = self.cols;
        const base = @as(usize, top) * stride;
        const total = (@as(usize, bot - top) + 1) * stride;
        const shift = @as(usize, n) * stride;
        if (shift < total) {
            std.mem.copyBackwards(Cell, self.cells[base + shift .. base + total], self.cells[base .. base + (total - shift)]);
        }
        var r: u16 = top;
        while (r < top + n and r <= bot) : (r += 1) self.eraseCells(r, 0, self.cols);
    }

    fn lineFeed(self: *Terminal) void {
        if (self.cur_row == self.scroll_bot) {
            self.scrollUp(1);
        } else if (self.cur_row + 1 < self.rows) {
            self.cur_row += 1;
        }
    }

    fn reverseIndex(self: *Terminal) void {
        if (self.cur_row == self.scroll_top) {
            self.scrollDown(1);
        } else if (self.cur_row > 0) {
            self.cur_row -= 1;
        }
    }

    fn setCursor(self: *Terminal, row: i32, col: i32) void {
        var r = if (row < 0) 0 else @as(u16, @intCast(@min(row, 32000)));
        var c = if (col < 0) 0 else @as(u16, @intCast(@min(col, 32000)));
        if (self.origin_mode) {
            r = @intCast(@min(@as(i32, self.scroll_top) + @as(i32, r), @as(i32, self.scroll_bot)));
        } else if (r >= self.rows) {
            r = self.rows - 1;
        }
        if (c >= self.cols) c = self.cols - 1;
        self.cur_row = r;
        self.cur_col = c;
        self.wrap_pending = false;
    }

    fn tab(self: *Terminal, n: u16) void {
        var i: u16 = 0;
        while (i < n) : (i += 1) {
            const next = (self.cur_col / 8 + 1) * 8;
            self.cur_col = @min(next, self.cols - 1);
        }
        self.wrap_pending = false;
    }

    fn putChar(self: *Terminal, cp: u32) void {
        const width = runeWidth(cp);
        if (width == 0) return; // combining marks are dropped, not worth a second buffer

        if (self.wrap_pending) {
            self.wrap_pending = false;
            self.cur_col = 0;
            self.lineFeed();
        }
        if (width == 2 and @as(u32, self.cur_col) + 1 >= self.cols) {
            if (self.autowrap) {
                self.cur_col = 0;
                self.lineFeed();
            } else {
                self.cur_col = self.cols - 1;
            }
        }
        if (self.insert_mode) {
            const row_base = @as(usize, self.cur_row) * self.cols;
            const c = @as(usize, self.cur_col);
            const w: usize = width;
            const avail = self.cols - c;
            if (w < avail) {
                std.mem.copyBackwards(Cell, self.cells[row_base + c + w .. row_base + self.cols], self.cells[row_base + c .. row_base + self.cols - w]);
            }
        }
        const cell = Cell{ .cp = cp, .fg = self.pen_fg, .bg = self.pen_bg, .attr = self.pen_attr };
        self.cells[self.idx(self.cur_row, self.cur_col)] = cell;
        if (width == 2 and self.cur_col + 1 < self.cols) {
            self.cells[self.idx(self.cur_row, self.cur_col + 1)] = .{ .cp = 0, .fg = self.pen_fg, .bg = self.pen_bg, .attr = self.pen_attr };
        }
        const next = @as(u32, self.cur_col) + width;
        if (next >= self.cols) {
            self.cur_col = self.cols - 1;
            if (self.autowrap) self.wrap_pending = true;
        } else {
            self.cur_col = @intCast(next);
        }
    }

    fn eraseInDisplay(self: *Terminal, mode: i32) void {
        switch (mode) {
            0 => {
                self.eraseCells(self.cur_row, self.cur_col, self.cols);
                var r: u16 = self.cur_row + 1;
                while (r < self.rows) : (r += 1) self.eraseCells(r, 0, self.cols);
            },
            1 => {
                var r: u16 = 0;
                while (r < self.cur_row) : (r += 1) self.eraseCells(r, 0, self.cols);
                self.eraseCells(self.cur_row, 0, self.cur_col + 1);
            },
            2 => {
                var r: u16 = 0;
                while (r < self.rows) : (r += 1) self.eraseCells(r, 0, self.cols);
            },
            else => {},
        }
    }

    fn eraseInLine(self: *Terminal, mode: i32) void {
        switch (mode) {
            0 => self.eraseCells(self.cur_row, self.cur_col, self.cols),
            1 => self.eraseCells(self.cur_row, 0, self.cur_col + 1),
            2 => self.eraseCells(self.cur_row, 0, self.cols),
            else => {},
        }
    }

    // ------------------------------------------------------------------ SGR

    fn setColor256(self: *Terminal, is_fg: bool, n: i32) void {
        const color = color256(n);
        if (is_fg) self.pen_fg = color else self.pen_bg = color;
    }

    fn sgr(self: *Terminal) void {
        var i: u8 = 0;
        if (self.nparam == 0) {
            self.pen_fg = COLOR_DEFAULT;
            self.pen_bg = COLOR_DEFAULT;
            self.pen_attr = 0;
            return;
        }
        while (i < self.nparam) : (i += 1) {
            const p = if (self.params[i] < 0) 0 else self.params[i];
            switch (p) {
                0 => {
                    self.pen_fg = COLOR_DEFAULT;
                    self.pen_bg = COLOR_DEFAULT;
                    self.pen_attr = 0;
                },
                1 => self.pen_attr |= ATTR_BOLD,
                2 => self.pen_attr |= ATTR_DIM,
                3 => self.pen_attr |= ATTR_ITALIC,
                4 => self.pen_attr |= ATTR_UNDERLINE,
                5, 6 => self.pen_attr |= ATTR_BLINK,
                7 => self.pen_attr |= ATTR_REVERSE,
                8 => self.pen_attr |= ATTR_HIDDEN,
                9 => self.pen_attr |= ATTR_STRIKE,
                21, 22 => self.pen_attr &= ~(ATTR_BOLD | ATTR_DIM),
                23 => self.pen_attr &= ~ATTR_ITALIC,
                24 => self.pen_attr &= ~ATTR_UNDERLINE,
                25 => self.pen_attr &= ~ATTR_BLINK,
                27 => self.pen_attr &= ~ATTR_REVERSE,
                28 => self.pen_attr &= ~ATTR_HIDDEN,
                29 => self.pen_attr &= ~ATTR_STRIKE,
                30...37 => self.pen_fg = palette[@intCast(p - 30)],
                39 => self.pen_fg = COLOR_DEFAULT,
                40...47 => self.pen_bg = palette[@intCast(p - 40)],
                49 => self.pen_bg = COLOR_DEFAULT,
                90...97 => self.pen_fg = palette[@intCast(p - 90 + 8)],
                100...107 => self.pen_bg = palette[@intCast(p - 100 + 8)],
                38, 48 => {
                    const is_fg = p == 38;
                    if (i + 1 >= self.nparam) break;
                    i += 1;
                    const kind = if (self.params[i] < 0) 0 else self.params[i];
                    if (kind == 5) {
                        if (i + 1 >= self.nparam) break;
                        i += 1;
                        self.setColor256(is_fg, self.params[i]);
                    } else if (kind == 2) {
                        // 38;2;r;g;b or 38:2::r:g:b (an empty colour-space slot)
                        var rgb: [3]i32 = .{ 0, 0, 0 };
                        var got: u8 = 0;
                        var j: u8 = 0;
                        while (j < 5 and i + 1 < self.nparam) : (j += 1) {
                            i += 1;
                            const v = self.params[i];
                            if (v < 0) continue;
                            if (got < 3) {
                                rgb[got] = v;
                                got += 1;
                            }
                        }
                        if (got == 3) {
                            const color = (@as(u32, @intCast(@min(rgb[0], 255))) << 16) |
                                (@as(u32, @intCast(@min(rgb[1], 255))) << 8) |
                                @as(u32, @intCast(@min(rgb[2], 255)));
                            if (is_fg) self.pen_fg = color else self.pen_bg = color;
                        }
                    }
                },
                else => {},
            }
        }
    }

    fn color256(n_in: i32) u32 {
        const n: u32 = if (n_in < 0) 0 else @intCast(@min(n_in, 255));
        if (n < 16) return palette[n];
        if (n < 232) {
            const steps = [6]u32{ 0, 95, 135, 175, 215, 255 };
            const i = n - 16;
            const r = steps[(i / 36) % 6];
            const g = steps[(i / 6) % 6];
            const b = steps[i % 6];
            return (r << 16) | (g << 8) | b;
        }
        const v = 8 + (n - 232) * 10;
        return (v << 16) | (v << 8) | v;
    }

    // ---------------------------------------------------------------- modes

    fn setMode(self: *Terminal, mode: i32, on: bool, private: bool) void {
        if (!private) {
            switch (mode) {
                4 => self.insert_mode = on,
                else => {},
            }
            return;
        }
        switch (mode) {
            7 => self.autowrap = on,
            6 => {
                self.origin_mode = on;
                self.setCursor(0, 0);
            },
            25 => self.cursor_visible = on,
            47, 1047, 1049 => {
                if (on) self.enterAlt() else self.leaveAlt();
            },
            2004 => self.bracketed_paste = on,
            else => {},
        }
    }

    fn enterAlt(self: *Terminal) void {
        if (self.using_alt) return;
        if (self.alt_cells == null) {
            self.alt_cells = self.alloc.alloc(Cell, self.cells.len) catch return;
        }
        const alt = self.alt_cells.?;
        @memset(alt, blank_cell);
        @memcpy(alt, self.cells);
        @memset(self.cells, blank_cell);
        self.saved_row = self.cur_row;
        self.saved_col = self.cur_col;
        self.using_alt = true;
        self.cur_row = 0;
        self.cur_col = 0;
    }

    fn leaveAlt(self: *Terminal) void {
        if (!self.using_alt) return;
        if (self.alt_cells) |alt| @memcpy(self.cells, alt);
        self.using_alt = false;
        self.cur_row = @min(self.saved_row, self.rows - 1);
        self.cur_col = @min(self.saved_col, self.cols - 1);
    }

    fn reset(self: *Terminal) void {
        self.pen_fg = COLOR_DEFAULT;
        self.pen_bg = COLOR_DEFAULT;
        self.pen_attr = 0;
        self.autowrap = true;
        self.insert_mode = false;
        self.origin_mode = false;
        self.cursor_visible = true;
        self.scroll_top = 0;
        self.scroll_bot = self.rows - 1;
        self.cur_row = 0;
        self.cur_col = 0;
        self.wrap_pending = false;
        self.using_alt = false;
        @memset(self.cells, blank_cell);
        self.dirty = true;
    }

    // --------------------------------------------------------------- output

    fn respond(self: *Terminal, text: []const u8) void {
        const room = self.responses.len - self.resp_len;
        const n = @min(room, text.len);
        @memcpy(self.responses[self.resp_len .. self.resp_len + n], text[0..n]);
        self.resp_len += n;
    }

    pub fn takeResponses(self: *Terminal, out: []u8) []const u8 {
        const n = @min(out.len, self.resp_len);
        @memcpy(out[0..n], self.responses[0..n]);
        self.resp_len = 0;
        return out[0..n];
    }

    // --------------------------------------------------------------- parser

    pub fn feed(self: *Terminal, bytes: []const u8) void {
        if (bytes.len == 0) return;
        for (bytes) |b| self.feedByte(b);
        self.dirty = true;
        self.version +%= 1;
    }

    fn param(self: *const Terminal, i: u8, default_value: i32) i32 {
        if (i >= self.nparam) return default_value;
        return if (self.params[i] < 0) default_value else self.params[i];
    }

    fn pushParam(self: *Terminal) void {
        if (self.nparam < self.params.len) {
            self.params[self.nparam] = if (self.has_cur) self.cur_param else -1;
            self.nparam += 1;
        }
        self.cur_param = 0;
        self.has_cur = false;
    }

    fn feedByte(self: *Terminal, b: u8) void {
        switch (self.state) {
            .ground => switch (b) {
                0x1b => self.state = .esc,
                0x0d => {
                    self.cur_col = 0;
                    self.wrap_pending = false;
                },
                0x0a, 0x0b, 0x0c => {
                    self.lineFeed();
                    self.wrap_pending = false;
                },
                0x09 => self.tab(1),
                0x08 => {
                    if (self.cur_col > 0) self.cur_col -= 1;
                    self.wrap_pending = false;
                },
                0x00...0x07, 0x0e...0x1a, 0x1c...0x1f, 0x7f => {},
                else => self.utf8Push(b),
            },
            .esc => switch (b) {
                '[' => {
                    self.state = .csi;
                    self.nparam = 0;
                    self.cur_param = 0;
                    self.has_cur = false;
                    self.private = 0;
                },
                ']', 'P', '^', '_' => self.state = .osc,
                '(', ')', '*', '+' => self.state = .charset,
                '7' => {
                    self.saved_row = self.cur_row;
                    self.saved_col = self.cur_col;
                    self.state = .ground;
                },
                '8' => {
                    self.cur_row = @min(self.saved_row, self.rows - 1);
                    self.cur_col = @min(self.saved_col, self.cols - 1);
                    self.state = .ground;
                },
                'D' => {
                    self.lineFeed();
                    self.state = .ground;
                },
                'E' => {
                    self.cur_col = 0;
                    self.lineFeed();
                    self.state = .ground;
                },
                'M' => {
                    self.reverseIndex();
                    self.state = .ground;
                },
                'c' => {
                    self.reset();
                    self.state = .ground;
                },
                '=', '>', '\\' => self.state = .ground,
                else => self.state = .ground,
            },
            .charset => self.state = .ground,
            .csi => {
                switch (b) {
                    '0'...'9' => {
                        self.cur_param = @min(self.cur_param * 10 + @as(i32, b - '0'), 65535);
                        self.has_cur = true;
                    },
                    ';', ':' => self.pushParam(),
                    '?', '>', '<', '=' => self.private = b,
                    ' ' => {},
                    else => {
                        if (b >= 0x40 and b <= 0x7e) {
                            if (self.has_cur or self.nparam > 0) self.pushParam();
                            self.csiDispatch(b);
                            self.state = .ground;
                        }
                    },
                }
            },
            .osc => {
                if (b == 0x07) {
                    self.state = .ground;
                } else if (b == 0x1b) {
                    self.state = .osc_esc;
                }
            },
            .osc_esc => {
                self.state = if (b == '\\') .ground else .osc;
            },
        }
    }

    fn csiDispatch(self: *Terminal, final: u8) void {
        const n: i32 = self.param(0, 1);
        switch (final) {
            'A' => self.setCursor(@as(i32, self.cur_row) - @max(n, 1), self.cur_col),
            'B' => self.setCursor(@as(i32, self.cur_row) + @max(n, 1), self.cur_col),
            'C' => self.setCursor(self.cur_row, @as(i32, self.cur_col) + @max(n, 1)),
            'D' => self.setCursor(self.cur_row, @as(i32, self.cur_col) - @max(n, 1)),
            'E' => self.setCursor(@as(i32, self.cur_row) + @max(n, 1), 0),
            'F' => self.setCursor(@as(i32, self.cur_row) - @max(n, 1), 0),
            'G', '`' => self.setCursor(self.cur_row, @max(n, 1) - 1),
            'd' => self.setCursor(@max(n, 1) - 1, self.cur_col),
            'H', 'f' => self.setCursor(@max(self.param(0, 1), 1) - 1 - @as(i32, if (self.origin_mode) self.scroll_top else 0), @max(self.param(1, 1), 1) - 1),
            'J' => self.eraseInDisplay(self.param(0, 0)),
            'K' => self.eraseInLine(self.param(0, 0)),
            'L' => {
                if (self.cur_row >= self.scroll_top and self.cur_row <= self.scroll_bot) {
                    const saved_top = self.scroll_top;
                    self.scroll_top = self.cur_row;
                    self.scrollDown(@intCast(@max(n, 1)));
                    self.scroll_top = saved_top;
                }
            },
            'M' => {
                if (self.cur_row >= self.scroll_top and self.cur_row <= self.scroll_bot) {
                    const saved_top = self.scroll_top;
                    self.scroll_top = self.cur_row;
                    self.scrollUp(@intCast(@max(n, 1)));
                    self.scroll_top = saved_top;
                }
            },
            'P' => {
                const count = @min(@as(u16, @intCast(@max(n, 1))), self.cols - self.cur_col);
                const row_base = @as(usize, self.cur_row) * self.cols + self.cur_col;
                const tail = self.cols - self.cur_col - count;
                if (tail > 0) {
                    std.mem.copyForwards(Cell, self.cells[row_base .. row_base + tail], self.cells[row_base + count .. row_base + count + tail]);
                }
                self.eraseCells(self.cur_row, self.cols - count, self.cols);
            },
            '@' => {
                const count = @min(@as(u16, @intCast(@max(n, 1))), self.cols - self.cur_col);
                const row_base = @as(usize, self.cur_row) * self.cols + self.cur_col;
                const tail = self.cols - self.cur_col - count;
                if (tail > 0) {
                    std.mem.copyBackwards(Cell, self.cells[row_base + count .. row_base + count + tail], self.cells[row_base .. row_base + tail]);
                }
                self.eraseCells(self.cur_row, self.cur_col, self.cur_col + count);
            },
            'X' => {
                const count = @min(@as(u16, @intCast(@max(n, 1))), self.cols - self.cur_col);
                self.eraseCells(self.cur_row, self.cur_col, self.cur_col + count);
            },
            'S' => self.scrollUp(@intCast(@max(n, 1))),
            'T' => self.scrollDown(@intCast(@max(n, 1))),
            'r' => {
                const top: i32 = self.param(0, 1);
                const bot: i32 = self.param(1, @as(i32, self.rows));
                if (top >= 1 and bot <= self.rows and top < bot) {
                    self.scroll_top = @intCast(top - 1);
                    self.scroll_bot = @intCast(bot - 1);
                    self.setCursor(0, 0);
                }
            },
            'm' => self.sgr(),
            'h' => self.setMode(n, true, self.private == '?'),
            'l' => self.setMode(n, false, self.private == '?'),
            's' => {
                self.saved_row = self.cur_row;
                self.saved_col = self.cur_col;
            },
            'u' => {
                self.cur_row = @min(self.saved_row, self.rows - 1);
                self.cur_col = @min(self.saved_col, self.cols - 1);
            },
            'n' => {
                if (n == 5) {
                    self.respond("\x1b[0n");
                } else if (n == 6) {
                    var buf: [32]u8 = undefined;
                    const text = std.fmt.bufPrint(&buf, "\x1b[{d};{d}R", .{ self.cur_row + 1, self.cur_col + 1 }) catch return;
                    self.respond(text);
                }
            },
            'c' => self.respond("\x1b[?1;2c"),
            't' => {},
            else => {},
        }
    }

    fn utf8Push(self: *Terminal, b: u8) void {
        if (self.utf8_need == 0) {
            if (b < 0x80) {
                self.putChar(b);
                return;
            }
            self.utf8_need = if ((b & 0xe0) == 0xc0) 2 else if ((b & 0xf0) == 0xe0) 3 else if ((b & 0xf8) == 0xf0) 4 else 1;
            self.utf8_len = 1;
            self.utf8_buf[0] = b;
            if (self.utf8_need == 1) {
                self.utf8_need = 0;
                self.putChar(0xfffd);
            }
            return;
        }
        self.utf8_buf[self.utf8_len] = b;
        self.utf8_len += 1;
        if (self.utf8_len == self.utf8_need) {
            const cp = decodeUtf8(self.utf8_buf[0..self.utf8_len]) orelse 0xfffd;
            self.utf8_need = 0;
            self.utf8_len = 0;
            self.putChar(cp);
        }
    }

    /// Copies rows*cols*4 u32 words of the visible window (history aware).
    pub fn snapshot(self: *Terminal, dst: []u32) usize {
        const n = @as(usize, self.rows) * self.cols * 4;
        if (dst.len < n) return 0;
        const off: u32 = if (self.using_alt) 0 else @min(self.offset, self.hist_count);
        const stride = @as(usize, self.cols) * 4;
        const hist_count: i64 = @intCast(self.hist_count);

        var r: usize = 0;
        while (r < self.rows) : (r += 1) {
            const out = dst[r * stride .. r * stride + stride];
            const line = hist_count - @as(i64, @intCast(off)) + @as(i64, @intCast(r));
            if (line >= 0 and line < hist_count) {
                const src: [*]const u32 = @ptrCast(histRowConst(self, @intCast(line)).ptr);
                @memcpy(out, src[0..stride]);
            } else if (line >= hist_count) {
                const srow = @as(usize, @intCast(line - hist_count));
                if (srow < @as(usize, self.rows)) {
                    const base = srow * self.cols;
                    const src: [*]const u32 = @ptrCast(self.cells[base..].ptr);
                    @memcpy(out, src[0..stride]);
                } else {
                    fillBlank(out);
                }
            } else {
                fillBlank(out);
            }
        }
        return n;
    }

    /// 绝对行号（0 = 回滚缓冲里最老的一行）的文本，行尾空白去掉。
    pub fn lineText(self: *const Terminal, line: i64, out: *std.ArrayList(u8)) !void {
        if (line < 0 or line >= @as(i64, @intCast(self.totalLines()))) return;
        const cells: []const Cell = if (line < @as(i64, @intCast(self.hist_count)))
            histRowConst(self, @intCast(line))
        else blk: {
            const srow = @as(usize, @intCast(line - @as(i64, @intCast(self.hist_count))));
            const base = srow * self.cols;
            break :blk self.cells[base .. base + self.cols];
        };

        var end: usize = 0;
        var i: usize = 0;
        while (i < cells.len) : (i += 1) {
            const cp = cells[i].cp;
            if (cp != ' ' and cp != 0) end = i + 1;
        }
        i = 0;
        while (i < end) : (i += 1) {
            const cp = cells[i].cp;
            if (cp == 0) continue;  // 宽字符的占位格
            try appendUtf8(out, cp);
        }
    }

    pub fn cursorWord(self: *const Terminal) u32 {
        const visible: u32 = if (self.cursor_visible) 1 else 0;
        return (@as(u32, self.cur_row) << 17) | (@as(u32, self.cur_col) << 2) | visible;
    }
};


fn histRowConst(term: *const Terminal, i: u32) []const Cell {
    if (term.hist_cap == 0) return &[_]Cell{};
    const slot = (term.hist_head + i) % term.hist_cap;
    const base = @as(usize, slot) * term.cols;
    return term.hist[base .. base + term.cols];
}

fn fillBlank(out: []u32) void {
    var i: usize = 0;
    while (i + 3 < out.len) : (i += 4) {
        out[i] = ' ';
        out[i + 1] = COLOR_DEFAULT;
        out[i + 2] = COLOR_DEFAULT;
        out[i + 3] = 0;
    }
}

pub fn appendUtf8(out: *std.ArrayList(u8), cp: u32) !void {
    if (cp <= 0x7f) {
        try out.append(@intCast(cp));
    } else if (cp <= 0x7ff) {
        try out.append(@intCast(0xc0 | (cp >> 6)));
        try out.append(@intCast(0x80 | (cp & 0x3f)));
    } else if (cp <= 0xffff) {
        try out.append(@intCast(0xe0 | (cp >> 12)));
        try out.append(@intCast(0x80 | ((cp >> 6) & 0x3f)));
        try out.append(@intCast(0x80 | (cp & 0x3f)));
    } else {
        try out.append(@intCast(0xf0 | (cp >> 18)));
        try out.append(@intCast(0x80 | ((cp >> 12) & 0x3f)));
        try out.append(@intCast(0x80 | ((cp >> 6) & 0x3f)));
        try out.append(@intCast(0x80 | (cp & 0x3f)));
    }
}

fn decodeUtf8(bytes: []const u8) ?u32 {
    var cp: u32 = 0;
    for (bytes) |b| {
        if (cp == 0) {
            cp = switch (bytes.len) {
                2 => b & 0x1f,
                3 => b & 0x0f,
                4 => b & 0x07,
                else => return null,
            };
        } else {
            if ((b & 0xc0) != 0x80) return null;
            cp = (cp << 6) | (b & 0x3f);
        }
    }
    return cp;
}

pub fn runeWidth(cp: u32) u8 {
    if (cp == 0) return 0;
    if (cp < 0x20 or (cp >= 0x7f and cp < 0xa0)) return 0;
    if ((cp >= 0x0300 and cp <= 0x036f) or
        (cp >= 0x0483 and cp <= 0x0489) or
        (cp >= 0x0591 and cp <= 0x05bd) or
        (cp >= 0x0610 and cp <= 0x061a) or
        (cp >= 0x064b and cp <= 0x065f) or
        (cp >= 0x1ab0 and cp <= 0x1aff) or
        (cp >= 0x1dc0 and cp <= 0x1dff) or
        (cp >= 0x20d0 and cp <= 0x20ff) or
        (cp >= 0xfe00 and cp <= 0xfe0f) or
        (cp >= 0xfe20 and cp <= 0xfe2f) or
        (cp >= 0xe0100 and cp <= 0xe01ef)) return 0;
    if (isWide(cp)) return 2;
    return 1;
}

fn isWide(cp: u32) bool {
    return (cp >= 0x1100 and cp <= 0x115f) or
        (cp >= 0x2e80 and cp <= 0x303e) or
        (cp >= 0x3041 and cp <= 0x33ff) or
        (cp >= 0x3400 and cp <= 0x4dbf) or
        (cp >= 0x4e00 and cp <= 0x9fff) or
        (cp >= 0xa000 and cp <= 0xa4cf) or
        (cp >= 0xa960 and cp <= 0xa97f) or
        (cp >= 0xac00 and cp <= 0xd7a3) or
        (cp >= 0xf900 and cp <= 0xfaff) or
        (cp >= 0xfe10 and cp <= 0xfe19) or
        (cp >= 0xfe30 and cp <= 0xfe6f) or
        (cp >= 0xff00 and cp <= 0xff60) or
        (cp >= 0xffe0 and cp <= 0xffe6) or
        (cp >= 0x1f300 and cp <= 0x1f64f) or
        (cp >= 0x1f900 and cp <= 0x1f9ff) or
        (cp >= 0x20000 and cp <= 0x3fffd);
}
