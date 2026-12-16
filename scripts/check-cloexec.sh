#!/usr/bin/env bash
# check-cloexec — 守「库内建的 fd 一律原子带 CLOEXEC」（W1 / S87）。
#
# 为什么要 grep 守门：漏了 CLOEXEC 在单线程测试里**完全看不见**——短暂打开
# 的 fd 在 spawn 之前就关了。只有宿主多线程、另一条线程恰在打开期间
# fork+exec 时，子进程才继承到它（下游 strake 反馈 #21 / CLOEXEC 普查，
# 2026-12-16 发现 bitcask.meta / 同义词表 / jieba 词典探测 / 整文件读 /
# ckpt 读五处漏网）。运行期覆盖见 tests/process_isolation_test.cpp 的
# TransientReadOpensAreNotInheritedUnderConcurrentSpawn。
#
# 规则（扫 src include c_api tools，注释行不算）：
#   1. 不用 std::ifstream / ofstream / fstream —— libstdc++ 的 filebuf 走不带
#      "e" 的 fopen。读改走 detail::open_read_cloexec / read_file_bytes，
#      写走 fopen_utf8 / AtomicFileWriter / io::open_handle。
#   2. 不直接调 std::fopen / ::fopen —— 走 detail::fopen_utf8（自动补 "e"）。
#   3. io::File::open / io::PosixFile::open / io::open_handle 的调用必须带
#      OpenFlag::kCloseOnExec；flag 先拼进局部变量 `flags` 再传的写法放行
#      （data_file.cpp / file_lock.cpp，拼装处紧挨着调用）。
#   4. 不直接调 ::open / ::pipe / ::dup / ::socket / ::creat / mkstemp 等
#      ——需要时先进 io 后端，在那里带 O_CLOEXEC / pipe2 / dup3 / SOCK_CLOEXEC。
#
# 用法：scripts/check-cloexec.sh [根目录，默认 .]
# 退出码：0 = 干净，1 = 有违规。

set -uo pipefail
root="${1:-.}"
cd "$root" || exit 2

# io 后端与 file_util（包装本身）放行；它们各自带 O_CLOEXEC / "e"。
ALLOW='src/io/posix_file.cpp|src/io/win32_file.cpp|include/bitcask/detail/file_util.hpp'

files=$(find src include c_api tools -type f \( -name '*.cpp' -o -name '*.hpp' -o -name '*.h' \) 2>/dev/null)

# 调用常跨行：先去掉行尾 // 注释，再把以 ( , | 结尾的行与下一行拼起来扫
# （同 check-path-encoding.sh）。整行注释去完就是空行，自然不命中。
joined=$(echo "$files" | xargs awk '{
             buf = $0
             sub(/[ \t]*\/\/.*$/, "", buf)
             n = 0
             while (buf ~ /[(,|][ \t]*$/ && n < 3 && (getline nxt) > 0) {
                 sub(/[ \t]*\/\/.*$/, "", nxt)
                 buf = buf " " nxt; n++
             }
             gsub(/[ \t]+/, " ", buf)
             print FILENAME ":" FNR ":" buf
           }' \
         | grep -vE "^($ALLOW):")

rc=0
report() {  # report <命中> <说明>
    if [[ -n "$1" ]]; then
        echo "FAIL: $2"
        echo "$1" | sed 's/^/   /'
        echo
        rc=1
    fi
}

report "$(echo "$joined" | grep -E 'std::(i|o)?fstream\b')" \
       'std::*fstream 打开的 fd 不带 CLOEXEC。读用 detail::open_read_cloexec / read_file_bytes，写用 fopen_utf8 / AtomicFileWriter。'

report "$(echo "$joined" | grep -E '(std::|[^_[:alnum:]]::|^[^:]+:[0-9]+: ?)fopen ?\(')" \
       '直接 fopen 不带 "e"。改用 bitcask::detail::fopen_utf8()。'

report "$(echo "$joined" | grep -E '(io::(Posix)?File::open|io::open_handle) ?\(' \
          | grep -v 'kCloseOnExec' \
          | grep -vE ', ?flags ?\)')" \
       'io::File::open / open_handle 未带 OpenFlag::kCloseOnExec。只读打开可直接用 detail::open_read_cloexec。'

report "$(echo "$joined" | grep -E '(^|[^_[:alnum:]>.])::(open|openat|creat|pipe|dup|dup2|socket|socketpair|accept|eventfd|epoll_create1?|inotify_init1?|memfd_create) ?\(|\bmkstemps? ?\(')" \
       '直接建 fd 的系统调用。放进 io 后端并原子带 CLOEXEC（O_CLOEXEC / pipe2 / dup3 / SOCK_CLOEXEC / mkostemp …）。'

if [[ $rc -eq 0 ]]; then
    echo "OK: CLOEXEC 约定：无违规"
fi
exit $rc
