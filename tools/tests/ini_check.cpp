// settings.ini comment rule (runtime/src/settings.h ini_strip, issue #37). Build + run:
//   clang++ -std=c++20 -I runtime/src tools/tests/ini_check.cpp -o ini_check && ./ini_check
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include "settings.h"

int main() {
    const std::string p = "data = D:\\Tokyo Mirage Sessions #FE Encore; PC";
    assert(ini_strip(p) == p);
    assert(ini_strip("NX_DATA=/games/#FE") == "NX_DATA=/games/#FE");
    assert(ini_strip("mods_disabled = a#1,b") == "mods_disabled = a#1,b");
    assert(ini_strip("fps = 120  ; cap") == "fps = 120  ");
    assert(ini_strip("; data = x") == "");
    assert(ini_strip("# data = D:\\#FE") == "");
    assert(ini_strip("plain") == "plain");
    puts("ini_check: ok");
}
