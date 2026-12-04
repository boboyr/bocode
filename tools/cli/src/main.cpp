// main.cpp - dispatch.
//
// argv[0] basename selects the command (so a symlink named `ls` works), and
// `zcli <command>` works as well.
#include "common.h"

#include <algorithm>
#include <cstring>

namespace {

void print_list() {
  std::vector<std::string> names;
  for (const auto& c : zc::commands()) names.push_back(c.name);
  std::sort(names.begin(), names.end());
  names.erase(std::unique(names.begin(), names.end()), names.end());
  for (const auto& n : names) zc::wrln(n);
}

void print_help(FILE* to) {
  std::vector<const zc::Command*> sorted;
  for (const auto& c : zc::commands()) sorted.push_back(&c);
  std::sort(sorted.begin(), sorted.end(),
            [](const zc::Command* a, const zc::Command* b) {
              return a->name < b->name;
            });
  std::fprintf(to,
               "zcli - small static coreutils-like multitool (C++17/POSIX)\n"
               "\n"
               "usage: zcli <command> [args...]\n"
               "       zcli --list            list command names\n"
               "       zcli --help            this help\n"
               "       <symlink-name> [args]  argv[0] selects the command\n"
               "\n"
               "commands (%zu):\n",
               sorted.size());
  size_t width = 0;
  for (auto* c : sorted) width = std::max(width, c->name.size());
  for (auto* c : sorted)
    std::fprintf(to, "  %-*s  %s\n", (int)width, c->name.c_str(),
                 c->help.c_str());
}

}  // namespace

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IOFBF, 1 << 16);
  if (argc < 1 || !argv[0]) return 0;
  std::string invoked = zc::base_name(argv[0]);
  zc::g_prog = invoked;

  // 1) argv[0] basename is itself a command -> run it directly.
  if (invoked != "zcli") {
    const zc::Command* c = zc::find_command(invoked);
    if (c) {
      zc::Args args;
      for (int i = 1; i < argc; i++) args.push_back(argv[i]);
      int rc = c->fn(args);
      zc::flush_out();
      return rc;
    }
  }

  // 2) zcli <command> [args...]
  if (argc < 2) {
    print_help(stderr);
    return 2;
  }
  std::string sub = argv[1];
  if (sub == "--list") {
    print_list();
    zc::flush_out();
    return 0;
  }
  if (sub == "--help" || sub == "-h" || sub == "help") {
    print_help(stdout);
    zc::flush_out();
    return 0;
  }
  if (sub == "--version" || sub == "-V") {
    zc::wrln("zcli 1.0");
    zc::flush_out();
    return 0;
  }
  if (sub == "--") {
    if (argc < 3) {
      print_help(stderr);
      return 2;
    }
    sub = argv[2];
    zc::Args args;
    for (int i = 3; i < argc; i++) args.push_back(argv[i]);
    const zc::Command* c = zc::find_command(sub);
    if (!c) {
      std::fprintf(stderr, "zcli: unknown command: %s\n", sub.c_str());
      return 127;
    }
    zc::g_prog = sub;
    int rc = c->fn(args);
    zc::flush_out();
    return rc;
  }
  const zc::Command* c = zc::find_command(sub);
  if (!c) {
    std::fprintf(stderr, "zcli: unknown command: %s\n", sub.c_str());
    return 127;
  }
  zc::g_prog = sub;
  zc::Args args;
  for (int i = 2; i < argc; i++) args.push_back(argv[i]);
  int rc = c->fn(args);
  zc::flush_out();
  return rc;
}
