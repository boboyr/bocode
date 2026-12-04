// editor.cpp - a small, self-contained full-screen text editor for zcli.
//
//   edit  [file]   nano-like: Ctrl-O / Ctrl-S save, Ctrl-X quit
//   zedit [file]   alias
//
// Design notes:
//   * Pure POSIX termios.  No ncurses, no <iostream>, no third-party code.
//   * The program owns the terminal while running: it switches to the
//     alternate screen, hides the cursor and puts stdin in raw mode.  A RAII
//     guard restores all three on *every* exit path, and fatal signals
//     restore them from the handler as a last resort.
//   * The buffer is a std::vector<std::string>; the cursor column is a byte
//     offset that is always kept on a UTF-8 character boundary, so CJK text
//     is never split by movement, insertion or backspace.
//   * Nothing is ever written to stdout through the buffered zc::wr() path
//     while raw mode is active; the frame is assembled in memory and written
//     with one ::write().
#include "common.h"

#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

namespace zc {
namespace {

// ---------------------------------------------------------------------------
// UTF-8 / display width helpers
// ---------------------------------------------------------------------------
const unsigned kReplacement = 0xFFFD;
const int kTabStop = 8;

bool is_cont(unsigned char c) { return (c & 0xC0) == 0x80; }

// Decode one code point at s[i].  len receives the number of bytes consumed
// (always >= 1).  Malformed sequences yield U+FFFD with len == 1 so callers
// can render them as a single '?' cell instead of emitting raw bytes.
unsigned cp_at(const std::string& s, size_t i, size_t& len) {
  len = 1;
  unsigned char c = (unsigned char)s[i];
  if (c < 0x80) return (unsigned)c;
  size_t need;
  unsigned cp;
  if ((c & 0xE0) == 0xC0) {
    need = 1;
    cp = c & 0x1Fu;
  } else if ((c & 0xF0) == 0xE0) {
    need = 2;
    cp = c & 0x0Fu;
  } else if ((c & 0xF8) == 0xF0) {
    need = 3;
    cp = c & 0x07u;
  } else {
    return kReplacement;
  }
  if (i + need >= s.size()) return kReplacement;
  for (size_t k = 1; k <= need; k++) {
    unsigned char d = (unsigned char)s[i + k];
    if (!is_cont(d)) return kReplacement;
    cp = (cp << 6) | (unsigned)(d & 0x3F);
  }
  if ((need == 1 && cp < 0x80) || (need == 2 && cp < 0x800) ||
      (need == 3 && cp < 0x10000))
    return kReplacement;  // overlong encoding
  if (cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu))
    return kReplacement;  // out of range / lone surrogate
  len = need + 1;
  return cp;
}

// Display width of one code point: 0 for combining marks, 2 for the East
// Asian wide ranges we care about, 1 otherwise.
int cp_width(unsigned cp) {
  if (cp == 0) return 0;
  if (cp < 0x20 || cp == 0x7F || cp == kReplacement) return 1;
  if (cp < 0x1100) return 1;
  if ((cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x1AB0 && cp <= 0x1AFF) ||
      (cp >= 0x1DC0 && cp <= 0x1DFF) || (cp >= 0x20D0 && cp <= 0x20FF) ||
      (cp >= 0xFE20 && cp <= 0xFE2F))
    return 0;
  if (cp == 0x2329 || cp == 0x232A) return 2;
  if ((cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0x303E) ||
      (cp >= 0x3041 && cp <= 0x33FF) || (cp >= 0x3400 && cp <= 0x4DBF) ||
      (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0xA000 && cp <= 0xA4CF) ||
      (cp >= 0xA960 && cp <= 0xA97F) || (cp >= 0xAC00 && cp <= 0xD7A3) ||
      (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFE10 && cp <= 0xFE19) ||
      (cp >= 0xFE30 && cp <= 0xFE6F) || (cp >= 0xFF00 && cp <= 0xFF60) ||
      (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x1F300 && cp <= 0x1F64F) ||
      (cp >= 0x1F900 && cp <= 0x1F9FF) || (cp >= 0x20000 && cp <= 0x2FFFD) ||
      (cp >= 0x30000 && cp <= 0x3FFFD))
    return 2;
  return 1;
}

int char_width(const std::string& s, size_t i, int col, size_t& len) {
  unsigned cp = cp_at(s, i, len);
  if (cp == '\t') return kTabStop - (col % kTabStop);
  return cp_width(cp);
}

// Display column of byte offset off (tabs expand to the next 8-column stop).
int col_of(const std::string& s, size_t off) {
  int col = 0;
  size_t i = 0;
  while (i < s.size() && i < off) {
    size_t len;
    int w = char_width(s, i, col, len);
    col += w;
    i += len;
  }
  return col;
}

size_t width_of(const std::string& s) {
  return (size_t)col_of(s, s.size());
}

// Byte offset of the character that covers display column target; a target
// inside a double-width character snaps to that character's first byte.
size_t off_at_col(const std::string& s, int target) {
  int col = 0;
  size_t i = 0;
  while (i < s.size()) {
    size_t len;
    int w = char_width(s, i, col, len);
    if (col + w > target) return i;
    col += w;
    i += len;
  }
  return s.size();
}

size_t prev_boundary(const std::string& s, size_t i) {
  if (i == 0) return 0;
  i--;
  size_t guard = 0;
  while (i > 0 && is_cont((unsigned char)s[i]) && guard++ < 4) i--;
  return i;
}

size_t next_boundary(const std::string& s, size_t i) {
  if (i >= s.size()) return s.size();
  i++;
  size_t guard = 0;
  while (i < s.size() && is_cont((unsigned char)s[i]) && guard++ < 4) i++;
  return i;
}

// Render s starting at display column xoff into exactly `width` display
// columns, padding with spaces.  Never emits a partial multi-byte sequence;
// a double-width character that does not fit becomes spaces.
std::string render_clipped(const std::string& s, int xoff, int width) {
  std::string out;
  if (width <= 0) return out;
  int col = 0;
  int filled = 0;
  size_t i = 0;
  while (i < s.size() && filled < width) {
    size_t len;
    int w = char_width(s, i, col, len);
    int a = col - xoff;
    int b = a + w;
    if (a >= width) break;
    int ca = a < 0 ? 0 : a;
    int cb = b > width ? width : b;
    if (cb > ca) {
      bool whole = (a >= 0) && (b <= width);
      if (!whole) {
        out.append((size_t)(cb - ca), ' ');
      } else {
        unsigned cp = cp_at(s, i, len);
        if (cp == kReplacement) {
          out.push_back('?');
        } else if (cp == '\t') {
          out.append((size_t)w, ' ');
        } else if (cp < 0x20 || cp == 0x7F) {
          out.push_back('?');
        } else {
          out.append(s, i, len);
        }
      }
      filled += cb - ca;
    }
    col += w;
    i += len;
    if (a >= 0 && b > width) break;
  }
  if (filled < width) out.append((size_t)(width - filled), ' ');
  return out;
}

// ---------------------------------------------------------------------------
// Key input
// ---------------------------------------------------------------------------
struct Key {
  enum Type {
    K_NONE,
    K_RESIZE,
    K_EOF,
    K_ESC,
    K_UTF8,
    K_CTRL,
    K_ENTER,
    K_BACKSPACE,
    K_DEL,
    K_LEFT,
    K_RIGHT,
    K_UP,
    K_DOWN,
    K_HOME,
    K_END,
    K_PGUP,
    K_PGDN
  } type = K_NONE;
  std::string text;  // one UTF-8 sequence for K_UTF8
  int ch = 0;        // control byte for K_CTRL
};

volatile sig_atomic_t g_resized = 0;

// Small pushback byte reader over STDIN_FILENO.
struct Input {
  std::string pending;
  size_t ppos = 0;
  std::string putback;

  void unget(unsigned char c) { putback.push_back((char)c); }

  // 1 = byte available, 0 = timeout, -1 = EOF/error, -2 = interrupted.
  int next(int timeout_ms, unsigned char& out) {
    for (;;) {
      if (!putback.empty()) {
        out = (unsigned char)putback.back();
        putback.pop_back();
        return 1;
      }
      if (ppos < pending.size()) {
        out = (unsigned char)pending[ppos++];
        return 1;
      }
      pending.clear();
      ppos = 0;
      struct pollfd pfd;
      pfd.fd = STDIN_FILENO;
      pfd.events = POLLIN;
      pfd.revents = 0;
      int pr = ::poll(&pfd, 1, timeout_ms);
      if (pr < 0) {
        if (errno == EINTR) return -2;
        return -1;
      }
      if (pr == 0) return 0;
      unsigned char tmp[128];
      ssize_t n = ::read(STDIN_FILENO, tmp, sizeof tmp);
      if (n < 0) {
        if (errno == EINTR) return -2;
        return -1;
      }
      if (n == 0) return -1;
      pending.assign((const char*)tmp, (size_t)n);
      ppos = 0;
    }
  }
};

Key make_key(Key::Type t) {
  Key k;
  k.type = t;
  return k;
}

// Parse the tail of (or a whole) CSI/SS3 sequence.  The first byte after ESC
// has already been consumed and is passed as `intro`.
Key read_escape(Input& in, unsigned char intro) {
  if (intro != '[' && intro != 'O') return make_key(Key::K_ESC);
  std::string seq;
  for (int i = 0; i < 8; i++) {
    unsigned char c;
    int r = in.next(40, c);
    if (r != 1) break;
    seq.push_back((char)c);
    if (c >= 0x40 && c <= 0x7E) break;  // final byte
  }
  if (seq.empty()) return make_key(Key::K_NONE);
  char fin = seq.back();
  std::string params = seq.substr(0, seq.size() - 1);
  switch (fin) {
    case 'A':
      return make_key(Key::K_UP);
    case 'B':
      return make_key(Key::K_DOWN);
    case 'C':
      return make_key(Key::K_RIGHT);
    case 'D':
      return make_key(Key::K_LEFT);
    case 'H':
      return make_key(Key::K_HOME);
    case 'F':
      return make_key(Key::K_END);
    case 'Z':
      return make_key(Key::K_NONE);  // shift-tab: ignored
    case '~': {
      if (params == "1" || params == "7") return make_key(Key::K_HOME);
      if (params == "4" || params == "8") return make_key(Key::K_END);
      if (params == "3") return make_key(Key::K_DEL);
      if (params == "5") return make_key(Key::K_PGUP);
      if (params == "6") return make_key(Key::K_PGDN);
      return make_key(Key::K_NONE);
    }
    default:
      return make_key(Key::K_NONE);
  }
}

Key read_key(Input& in) {
  for (;;) {
    if (g_resized) {
      g_resized = 0;
      return make_key(Key::K_RESIZE);
    }
    unsigned char c = 0;
    int r = in.next(-1, c);
    if (r == -2) {  // EINTR: a signal arrived, probably SIGWINCH
      if (g_resized) continue;
      continue;
    }
    if (r == 0) continue;
    if (r < 0) return make_key(Key::K_EOF);
    if (c == 0x1B) {
      unsigned char intro = 0;
      int r2 = in.next(40, intro);
      if (r2 != 1) return make_key(Key::K_ESC);
      return read_escape(in, intro);
    }
    if (c == '\r' || c == '\n') return make_key(Key::K_ENTER);
    if (c == 0x7F || c == 0x08) return make_key(Key::K_BACKSPACE);
    if (c < 0x20) {
      Key k = make_key(Key::K_CTRL);
      k.ch = (int)c;
      return k;
    }
    if (c < 0x80) {
      Key k = make_key(Key::K_UTF8);
      k.text.assign(1, (char)c);
      return k;
    }
    // Multi-byte UTF-8: collect the continuation bytes, tolerating a short
    // read by waiting briefly for the rest.
    std::string s(1, (char)c);
    size_t need = 0;
    if ((c & 0xE0) == 0xC0)
      need = 1;
    else if ((c & 0xF0) == 0xE0)
      need = 2;
    else if ((c & 0xF8) == 0xF0)
      need = 3;
    for (size_t i = 0; i < need; i++) {
      unsigned char d = 0;
      int rr = in.next(60, d);
      if (rr != 1) break;
      if (!is_cont(d)) {
        in.unget(d);
        break;
      }
      s.push_back((char)d);
    }
    Key k = make_key(Key::K_UTF8);
    k.text = s;
    return k;
  }
}

// ---------------------------------------------------------------------------
// Terminal: raw mode, alternate screen, signal safety
// ---------------------------------------------------------------------------
struct termios g_saved_tio;
volatile sig_atomic_t g_saved_ok = 0;
volatile sig_atomic_t g_raw_active = 0;

void raw_write(const char* p, size_t n) {
  while (n > 0) {
    ssize_t w = ::write(STDOUT_FILENO, p, n);
    if (w > 0) {
      p += w;
      n -= (size_t)w;
      continue;
    }
    if (w < 0 && errno == EINTR) continue;
    return;
  }
}

void out(const std::string& s) {
  if (!s.empty()) raw_write(s.data(), s.size());
}

void on_winch(int) { g_resized = 1; }

// Restore the terminal from a fatal signal, then die with the same signal so
// the parent sees the real cause.
void on_fatal(int sig) {
  static const char kReset[] = "\x1b[0m\x1b[?25h\x1b[?1049l";
  if (g_raw_active) {
    raw_write(kReset, sizeof kReset - 1);
    if (g_saved_ok) ::tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_saved_tio);
    g_raw_active = 0;
  }
  ::signal(sig, SIG_DFL);
  ::raise(sig);
}

struct SigGuard {
  struct sigaction old_winch;
  struct sigaction old_term;
  struct sigaction old_hup;
  struct sigaction old_quit;
  struct sigaction old_int;
  bool installed = false;

  void install() {
    if (installed) return;
    struct sigaction sa;
    std::memset(&sa, 0, sizeof sa);
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = on_winch;
    sa.sa_flags = 0;  // no SA_RESTART: we want read()/poll() to return EINTR
    ::sigaction(SIGWINCH, &sa, &old_winch);
    sa.sa_handler = on_fatal;
    ::sigaction(SIGTERM, &sa, &old_term);
    ::sigaction(SIGHUP, &sa, &old_hup);
    ::sigaction(SIGQUIT, &sa, &old_quit);
    ::sigaction(SIGINT, &sa, &old_int);
    installed = true;
  }
  void restore() {
    if (!installed) return;
    ::sigaction(SIGWINCH, &old_winch, nullptr);
    ::sigaction(SIGTERM, &old_term, nullptr);
    ::sigaction(SIGHUP, &old_hup, nullptr);
    ::sigaction(SIGQUIT, &old_quit, nullptr);
    ::sigaction(SIGINT, &old_int, nullptr);
    installed = false;
  }
  ~SigGuard() { restore(); }
};

struct TermGuard {
  bool active = false;

  bool enter(std::string& why) {
    if (!::isatty(STDIN_FILENO)) {
      why = "stdin is not a terminal";
      return false;
    }
    if (::tcgetattr(STDIN_FILENO, &g_saved_tio) != 0) {
      why = "cannot read terminal attributes";
      return false;
    }
    g_saved_ok = 1;
    struct termios t = g_saved_tio;
    t.c_iflag &= ~(tcflag_t)(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR |
                             ICRNL | IXON);
    t.c_oflag &= ~(tcflag_t)OPOST;  // the frame never contains '\n'
    t.c_lflag &= ~(tcflag_t)(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    t.c_cflag &= ~(tcflag_t)(CSIZE | PARENB);
    t.c_cflag |= (tcflag_t)CS8;
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    if (::tcsetattr(STDIN_FILENO, TCSAFLUSH, &t) != 0) {
      g_saved_ok = 0;
      why = "cannot set raw terminal mode";
      return false;
    }
    active = true;
    g_raw_active = 1;
    out("\x1b[?1049h\x1b[?25l\x1b[2J");
    return true;
  }

  void leave() {
    if (!active) return;
    active = false;
    out("\x1b[0m\x1b[2J\x1b[?25h\x1b[?1049l");
    if (g_saved_ok) ::tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_saved_tio);
    g_saved_ok = 0;
    g_raw_active = 0;
  }
  ~TermGuard() { leave(); }
};

// ---------------------------------------------------------------------------
// Editor state
// ---------------------------------------------------------------------------
struct Editor {
  std::string path;
  std::vector<std::string> lines{std::string()};
  size_t cy = 0;   // cursor line
  size_t cx = 0;   // cursor byte offset inside lines[cy] (char boundary)
  bool modified = false;
  bool is_new = true;
  bool trailing_nl = true;
  std::vector<std::string> clip;
  int want_col = -1;  // preferred display column for vertical movement
  int yoff = 0;
  int xoff = 0;
  int rows = 24;
  int cols = 80;
  std::string msg;
  bool quit = false;
  long long size_cache = -1;
  Input in;

  // -- buffer -------------------------------------------------------------
  void touch() {
    modified = true;
    size_cache = -1;
  }

  long long byte_size() {
    if (size_cache >= 0) return size_cache;
    long long n = 0;
    for (const auto& l : lines) n += (long long)l.size();
    if (lines.size() > 1) n += (long long)(lines.size() - 1);
    if (trailing_nl && n > 0) n += 1;
    size_cache = n;
    return n;
  }

  std::string serialize() const {
    std::string d;
    for (size_t i = 0; i < lines.size(); i++) {
      if (i) d.push_back('\n');
      d += lines[i];
    }
    if (trailing_nl && !d.empty()) d.push_back('\n');
    return d;
  }

  void split_into_lines(const std::string& d) {
    lines.clear();
    size_t start = 0;
    for (;;) {
      size_t nl = d.find('\n', start);
      if (nl == std::string::npos) {
        lines.push_back(d.substr(start));
        break;
      }
      lines.push_back(d.substr(start, nl - start));
      start = nl + 1;
    }
    if (trailing_nl && lines.size() > 1) lines.pop_back();
    if (lines.empty()) lines.push_back(std::string());
  }

  bool load(const std::string& p, std::string& err) {
    path = p;
    struct stat st;
    bool existed = (::stat(p.c_str(), &st) == 0);
    if (existed) {
      if (S_ISDIR(st.st_mode)) {
        err = p + ": is a directory";
        return false;
      }
      std::string data;
      if (!zc::read_all(p, data)) {
        err = p + ": cannot read file";
        return false;
      }
      is_new = false;
      trailing_nl = (!data.empty() && data.back() == '\n');
      split_into_lines(data);
      modified = false;
      size_cache = -1;
      return true;
    }
    if (errno != ENOENT) {
      err = p + ": " + std::strerror(errno);
      return false;
    }
    is_new = true;
    modified = false;
    lines.assign(1, std::string());
    trailing_nl = true;
    size_cache = -1;
    return true;
  }

  // -- geometry -----------------------------------------------------------
  void compute_size() {
    struct winsize ws;
    int r = 0, c = 0;
    const int fds[3] = {STDOUT_FILENO, STDERR_FILENO, STDIN_FILENO};
    for (int i = 0; i < 3; i++) {
      std::memset(&ws, 0, sizeof ws);
      if (::ioctl(fds[i], TIOCGWINSZ, &ws) == 0 && ws.ws_row && ws.ws_col) {
        r = (int)ws.ws_row;
        c = (int)ws.ws_col;
        break;
      }
    }
    if (r <= 0) r = 24;
    if (c <= 0) c = 80;
    if (r < 3) r = 3;    // title + status + hints
    if (c < 10) c = 10;  // clamp and keep working
    rows = r;
    cols = c;
  }

  int text_rows() const {
    int n = rows - 3;
    return n < 0 ? 0 : n;
  }

  static std::string go(int row, int col) {
    return "\x1b[" + std::to_string(row) + ";" + std::to_string(col) + "H";
  }

  int cursor_col() const { return col_of(lines[cy], cx); }

  void clamp_scroll() {
    int tr = text_rows();
    if (yoff < 0) yoff = 0;
    if (tr > 0) {
      if ((int)cy < yoff) yoff = (int)cy;
      if ((int)cy >= yoff + tr) yoff = (int)cy - tr + 1;
    } else {
      yoff = (int)cy;
    }
    if (yoff < 0) yoff = 0;
    int cdisp = cursor_col();
    if (xoff < 0) xoff = 0;
    if (cdisp < xoff) xoff = cdisp;
    if (cdisp >= xoff + cols) xoff = cdisp - cols + 1;
    if (xoff < 0) xoff = 0;
  }

  // -- drawing ------------------------------------------------------------
  std::string title_text() const {
    std::string t = path.empty() ? std::string("[No Name]") : zc::base_name(path);
    if (is_new) t += " [New]";
    if (modified) t += " (modified)";
    return t;
  }

  std::string status_text() {
    std::string s = " Ln " + std::to_string(cy + 1) + ", Col " +
                    std::to_string(cursor_col() + 1) + "   " +
                    std::to_string(byte_size()) + " bytes";
    if (!msg.empty()) s += "   " + msg;
    return s;
  }

  static std::string hints_text() {
    return " ^O Save  ^X Quit  ^K Cut  ^U Paste  ^G Help  ^C Pos  ^S Save";
  }

  void draw() {
    compute_size();
    clamp_scroll();
    std::string f;
    f.reserve((size_t)rows * (size_t)(cols * 2 + 16) + 64);
    f += "\x1b[?25l";

    // title
    f += go(1, 1);
    f += "\x1b[7m";
    f += render_clipped(title_text(), 0, cols);
    f += "\x1b[0m";

    // buffer area
    int tr = text_rows();
    for (int r = 0; r < tr; r++) {
      f += go(2 + r, 1);
      long li = (long)yoff + r;
      if (li >= 0 && li < (long)lines.size()) {
        f += "\x1b[K";
        f += render_clipped(lines[(size_t)li], xoff, cols);
      } else {
        f += "\x1b[K~";
      }
    }

    // status line
    f += go(rows - 1, 1);
    f += "\x1b[7m";
    f += render_clipped(status_text(), 0, cols);
    f += "\x1b[0m";

    // help/hints line
    f += go(rows, 1);
    f += "\x1b[7m";
    f += render_clipped(hints_text(), 0, cols);
    f += "\x1b[0m";

    // cursor
    int cr = 2 + ((int)cy - yoff);
    int cc = 1 + (cursor_col() - xoff);
    if (cr < 1) cr = 1;
    if (cr > rows) cr = rows;
    if (cc < 1) cc = 1;
    if (cc > cols) cc = cols;
    f += go(cr, cc);
    f += "\x1b[?25h";
    out(f);
  }

  // Draw only the status row (used for prompts and key questions).
  void draw_prompt(const std::string& text) {
    compute_size();
    std::string f = "\x1b[?25l";
    f += go(rows - 1, 1);
    f += "\x1b[7m";
    f += render_clipped(text, 0, cols);
    f += "\x1b[0m";
    int c = (int)width_of(text) + 1;
    if (c < 1) c = 1;
    if (c > cols) c = cols;
    f += go(rows - 1, c);
    f += "\x1b[?25h";
    out(f);
  }

  // Read a line of text on the status row.  Returns false on ESC/Ctrl-C.
  bool prompt(const std::string& label, std::string& result) {
    std::string buf;
    for (;;) {
      draw_prompt(label + buf);
      Key k = read_key(in);
      if (k.type == Key::K_RESIZE) continue;
      if (k.type == Key::K_EOF) return false;
      if (k.type == Key::K_ESC) return false;
      if (k.type == Key::K_CTRL && k.ch == 3) return false;
      if (k.type == Key::K_ENTER) {
        result = buf;
        return true;
      }
      if (k.type == Key::K_BACKSPACE) {
        if (!buf.empty()) buf.erase(prev_boundary(buf, buf.size()));
      } else if (k.type == Key::K_UTF8) {
        buf += k.text;
      }
    }
  }

  // 1 = yes, 2 = no, 0 = cancel.
  int ask_save() {
    static const char kQ[] = "Save modified buffer? (y/n/c) ";
    for (;;) {
      draw_prompt(kQ);
      Key k = read_key(in);
      if (k.type == Key::K_RESIZE) continue;
      if (k.type == Key::K_EOF) return 2;
      if (k.type == Key::K_ESC) return 0;
      if (k.type == Key::K_UTF8 && !k.text.empty()) {
        char c = k.text[0];
        if (c == 'y' || c == 'Y') return 1;
        if (c == 'n' || c == 'N') return 2;
        return 0;
      }
      if (k.type == Key::K_ENTER) return 2;
      if (k.type == Key::K_CTRL && k.ch == 3) return 0;
      return 0;  // any other key cancels
    }
  }

  // -- editing operations -------------------------------------------------
  void clamp_cursor() {
    if (cy >= lines.size()) cy = lines.size() - 1;
    if (cx > lines[cy].size()) cx = lines[cy].size();
    // never leave the cursor inside a UTF-8 sequence
    while (cx > 0 && is_cont((unsigned char)lines[cy][cx])) cx--;
  }

  void insert_text(const std::string& t) {
    lines[cy].insert(cx, t);
    cx += t.size();
    want_col = -1;
    touch();
  }

  void split_line() {
    std::string tail = lines[cy].substr(cx);
    lines[cy].erase(cx);
    lines.insert(lines.begin() + (std::ptrdiff_t)(cy + 1), tail);
    cy++;
    cx = 0;
    want_col = -1;
    touch();
  }

  void backspace() {
    if (cx > 0) {
      size_t p = prev_boundary(lines[cy], cx);
      lines[cy].erase(p, cx - p);
      cx = p;
    } else if (cy > 0) {
      size_t prev_len = lines[cy - 1].size();
      lines[cy - 1] += lines[cy];
      lines.erase(lines.begin() + (std::ptrdiff_t)cy);
      cy--;
      cx = prev_len;
    } else {
      return;
    }
    want_col = -1;
    touch();
  }

  void delete_at() {
    if (cx < lines[cy].size()) {
      size_t n = next_boundary(lines[cy], cx);
      lines[cy].erase(cx, n - cx);
    } else if (cy + 1 < lines.size()) {
      lines[cy] += lines[cy + 1];
      lines.erase(lines.begin() + (std::ptrdiff_t)(cy + 1));
    } else {
      return;
    }
    want_col = -1;
    touch();
  }

  void move_left() {
    want_col = -1;
    if (cx > 0) {
      cx = prev_boundary(lines[cy], cx);
    } else if (cy > 0) {
      cy--;
      cx = lines[cy].size();
    }
  }

  void move_right() {
    want_col = -1;
    if (cx < lines[cy].size()) {
      cx = next_boundary(lines[cy], cx);
    } else if (cy + 1 < lines.size()) {
      cy++;
      cx = 0;
    }
  }

  void move_vert(int delta) {
    if (delta < 0 && cy == 0) {
      cx = 0;
      want_col = -1;
      return;
    }
    if (delta > 0 && cy + 1 >= lines.size()) return;
    if (want_col < 0) want_col = col_of(lines[cy], cx);
    long t = (long)cy + delta;
    if (t < 0) t = 0;
    if (t >= (long)lines.size()) t = (long)lines.size() - 1;
    cy = (size_t)t;
    cx = off_at_col(lines[cy], want_col);
  }

  void cut_line() {
    clip.assign(1, lines[cy]);
    if (lines.size() == 1) {
      lines[0].clear();
    } else {
      lines.erase(lines.begin() + (std::ptrdiff_t)cy);
      if (cy >= lines.size()) cy = lines.size() - 1;
    }
    cx = 0;
    want_col = -1;
    touch();
    msg = "[Cut 1 line]";
  }

  void paste_clip() {
    if (clip.empty()) {
      msg = "[Nothing to paste]";
      return;
    }
    size_t at = cy + 1;
    if (at > lines.size()) at = lines.size();
    lines.insert(lines.begin() + (std::ptrdiff_t)at, clip.begin(), clip.end());
    cy = at;
    cx = 0;
    want_col = -1;
    touch();
    msg = "[Pasted " + zc::num((long long)clip.size()) + " line(s)]";
  }

  // -- file ---------------------------------------------------------------
  bool save() {
    if (path.empty()) {
      std::string name;
      if (!prompt("File name: ", name) || name.empty()) {
        msg = "[Save cancelled]";
        return false;
      }
      path = name;
      is_new = true;  // shown as [New] until the write succeeds
    }
    std::string data = serialize();
    if (!zc::write_all(path, data)) {
      msg = "[Error writing " + path + "]";
      return false;
    }
    modified = false;
    is_new = false;
    msg = "[Wrote " + zc::num((long long)lines.size()) + " lines]";
    return true;
  }

  void do_save() { save(); }

  void do_quit() {
    if (modified) {
      int a = ask_save();
      if (a == 0) return;
      if (a == 1 && !save()) return;
    }
    quit = true;
  }

  void show_pos() {
    msg = "[Ln " + std::to_string(cy + 1) + ", Col " +
          std::to_string(cursor_col() + 1) + ", line byte " +
          std::to_string(cx) + "]";
  }

  void show_help() {
    static const char* kItems[] = {
        " zcli edit - key help",
        "",
        "   Arrows / PgUp / PgDn    move the cursor",
        "   Home / End              start / end of line",
        "   Enter                   split the line",
        "   Backspace               delete before cursor, join lines",
        "   Delete                  delete at cursor, join lines",
        "   Ctrl-O  /  Ctrl-S       save the file",
        "   Ctrl-X                  quit (asks when modified)",
        "   Ctrl-K                  cut the current line",
        "   Ctrl-U                  paste the cut line below",
        "   Ctrl-C                  show the cursor position",
        "   Ctrl-G                  this help",
        "",
        "   Press any key to return to the buffer.",
    };
    const int n = (int)(sizeof kItems / sizeof kItems[0]);
    compute_size();
    std::string f = "\x1b[?25l\x1b[2J";
    f += go(1, 1);
    f += "\x1b[7m";
    f += render_clipped(" help ", 0, cols);
    f += "\x1b[0m";
    int row = 2;
    for (int i = 0; i < n && row < rows; i++, row++) {
      f += go(row, 1);
      f += "\x1b[K";
      f += render_clipped(kItems[i], 0, cols);
    }
    f += go(rows, 1);
    out(f);
    for (;;) {
      Key k = read_key(in);
      if (k.type == Key::K_RESIZE) continue;
      break;
    }
  }

  // -- dispatch -----------------------------------------------------------
  void handle(const Key& k) {
    switch (k.type) {
      case Key::K_UTF8:
        insert_text(k.text);
        break;
      case Key::K_ENTER:
        split_line();
        break;
      case Key::K_BACKSPACE:
        backspace();
        break;
      case Key::K_DEL:
        delete_at();
        break;
      case Key::K_LEFT:
        move_left();
        break;
      case Key::K_RIGHT:
        move_right();
        break;
      case Key::K_UP:
        move_vert(-1);
        break;
      case Key::K_DOWN:
        move_vert(1);
        break;
      case Key::K_HOME:
        cx = 0;
        want_col = -1;
        break;
      case Key::K_END:
        cx = lines[cy].size();
        want_col = -1;
        break;
      case Key::K_PGUP: {
        int step = text_rows() - 1;
        move_vert(step > 0 ? -step : -1);
        break;
      }
      case Key::K_PGDN: {
        int step = text_rows() - 1;
        move_vert(step > 0 ? step : 1);
        break;
      }
      case Key::K_CTRL:
        switch (k.ch) {
          case 15:  // Ctrl-O
          case 19:  // Ctrl-S
            do_save();
            break;
          case 24:  // Ctrl-X
            do_quit();
            break;
          case 11:  // Ctrl-K
            cut_line();
            break;
          case 21:  // Ctrl-U
            paste_clip();
            break;
          case 7:  // Ctrl-G
            show_help();
            break;
          case 3:  // Ctrl-C
            show_pos();
            break;
          case 12:  // Ctrl-L: redraw only
            break;
          default:
            break;
        }
        break;
      default:
        break;
    }
    if (cy >= lines.size()) cy = lines.size() - 1;
    clamp_cursor();
  }

  void run() {
    for (;;) {
      draw();
      Key k = read_key(in);
      msg.clear();
      if (k.type == Key::K_RESIZE) continue;
      if (k.type == Key::K_EOF) break;
      handle(k);
      if (quit) break;
    }
  }
};

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------
int edit_main(const Args& args) {
  if (args.size() > 1) {
    zc::err("usage: edit [file]");
    return 2;
  }
  // Hard rule: never block on a non-tty stdin (pipes, cron, scripts).
  if (!::isatty(STDIN_FILENO)) {
    zc::err("stdin is not a terminal");
    return 1;
  }

  Editor ed;
  if (!args.empty()) {
    std::string e;
    if (!ed.load(args[0], e)) {
      zc::err(e);
      return 1;
    }
  }

  // Nothing may be left in the stdio buffer: from here on we own fd 1.
  zc::flush_out();

  SigGuard sig;  // declared first: destroyed last
  sig.install();
  TermGuard term;
  std::string why;
  if (!term.enter(why)) {
    term.leave();
    zc::err(why);
    return 1;
  }
  ed.run();
  term.leave();
  return 0;
}

}  // namespace

// ---------------------------------------------------------------------------
// Registration
// ---------------------------------------------------------------------------
ZC_CMD("edit", edit_main, "minimal full-screen editor (Ctrl-O save, Ctrl-X quit)");
ZC_CMD("zedit", edit_main, "alias of edit");

}  // namespace zc
