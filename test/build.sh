#! /bin/sh
set -e

g++ -g3 -shared -o libtest.so libtest.cpp -fPIC
g++ -g3 -shared -o libtestnew.so libtestnew.cpp -fPIC

# Prefer a non-PIE test binary so replace/replacep of mysleep covers the far-jump path
# (low executable address -> high .so address). -rdynamic exports mysleep for replace by name.
# Fall back on older toolchains.
if ! g++ -g3 -no-pie -fno-pie -rdynamic -L"$PWD" -Wl,-rpath,'$ORIGIN' -o test test.cpp -ltest -ldl; then
    g++ -g3 -rdynamic -L"$PWD" -Wl,-rpath,'$ORIGIN' -o test test.cpp -ltest -ldl
fi

g++ -g3 -o hidden_shdr_target hidden_shdr_target.cpp -ldl
g++ -g3 -rdynamic -pthread -o thread_wait_target thread_wait_target.cpp
# hold_at_entry is pinned in libomitfp.cpp so the live loop stays in the first
# 8 bytes with or without compiler-inserted endbr64 (-fcf-protection).
# Put the functions in a .so so replace can near-jump inside the same high mapping.
g++ -g3 -O2 -fomit-frame-pointer -fPIC -shared -o libomitfp.so libomitfp.cpp
g++ -g3 -O2 -fomit-frame-pointer -L"$PWD" -Wl,-rpath,'$ORIGIN' -o omitfp_target omitfp_target.cpp -lomitfp
