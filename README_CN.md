# Acuens / sh

[English](README.md)

一个 POSIX Shell，带常用的 Bash 扩展，并内建近六十个工具：`find`、`grep`、`sed`、`sort`、`cp`、`rm`、`diff`、`xargs`、
`sha256sum`、`gzip`、`zstd` 以及构建脚本会用到的其余工具。纯 C99 从零写成，没有第三方库，不用 libm。单个文件约
260 KB（`acuens-sh`），同样的功能也是一个静态库（`libacuens_sh.a`）加一个头文件。现有脚本可以直接在 Linux、macOS、
Windows 上运行，不需要 MSYS2、Cygwin、BusyBox 或 WSL。

它从不调用 `fork()`。内建工具组成的管道在进程内运行，每一段一个线程，中间是内存环形缓冲；子 Shell 与 `$(...)`
是第二个上下文，在任何一方改动之前共享全部内容。Windows 上启动一个进程要好几毫秒，脚本慢不慢就差在这里：

| `find . -name '*.c' \| grep -v test \| sort \| wc -l`，1,000 个文件，Windows 11 | 中位数 |
| --- | ---: |
| MSYS2 Bash 5.3 加 GNU 工具，单次运行，含启动 | 约 100 ms |
| `acuens-sh`，单次运行，含启动 | 约 10 ms |
| 同一行在运行中的脚本里再次执行 | 约 1.1 ms |

* **语言**：完整的 POSIX Shell，加上带 `=~` 的 `[[ ]]`、`(( ))`、数组、`local`、`${x//a/b}`、`${x:1:2}`、`${x^^}`、
  `$'...'`、`<<<`、`<( )`、`{a,b}`、`{1..9}`、`set -euo pipefail`、`shopt -s nullglob`、`PIPESTATUS`，以及 EXIT、ERR、
  INT、TERM 上的 `trap`。不包含：`awk`、关联数组、别名、extglob、`mapfile`、协程、`select`。
* **工具**的输出与 GNU 逐字节一致，错误信息也一样：259 组脚本与 Debian 13 的 Bash、dash、coreutils、grep、sed、
  findutils、diffutils 对比。
* **适应 Windows**：UTF-8 文件名，任意长度的路径，`C:/x`、`C:\x`、`/c/x` 都认；含空格、引号、`\`、`%PATH%`、`&`
  的参数原样送达，批处理文件也不例外；脚本被中止时，它启动的程序以及这些程序的子进程一并结束。
* **不会卡死的正则**：`(a+)+b` 对五十个 `a` 只要微秒级。耗时最多是模式长度乘以文本长度。
* **运行不可信脚本**：`--restricted`（只能用只读的内建工具，外部程序须在名单里）、`--max-steps`，以及对嵌套深度、展开、
  管道、目录层数的上限；遇到指回上级的链接即停止深入；在库里还有完全不碰文件和程序的沙箱，以及可从其他线程调用的 `ash_cancel`。
* **哈希与压缩**（gzip、Zstandard、BLAKE3、CRC-32）来自 [acuens/pack](https://github.com/acuens/pack)，这是唯一的依赖，
  由 `deps.lock` 逐文件锁定；用 `-DASH_NO_PACK` 可以去掉它。

## 安装

从 [releases](https://github.com/acuens/sh/releases) 下载对应系统的文件，用 `SHA256SUMS.txt` 核对后直接运行，无需安装。
Windows 只需要 KERNEL32 与 UCRT，Linux 需要 glibc 2.34 或更新，macOS 需要 Apple 芯片与 12 或更新。

## 使用

```sh
acuens-sh build.sh --release          # 脚本和它的参数
acuens-sh -c 'grep -rn TODO src | sort | head'
acuens-sh < script.sh
acuens-sh                             # 终端交互，带历史记录
acuens-sh --restricted --allow=git --max-steps=100000 -c 'git log --oneline | wc -l'
acuens-sh -c 'help grep'              # 有哪些内建命令、各有什么选项
acuens-sh --selftest
acuens-sh --bench
```

退出码就是脚本的退出码；语法错误或选项错误为 2，126 与 127 和其他 Shell 相同，`--max-steps` 用完为 124。没有内建的命令
到 `PATH` 里找；想用系统自带的版本，就给出路径：`"$(type -P grep)"`。与 Bash、GNU 的差别，以及怎样从程序或
智能体里使用它，见 [`skills/acuens-sh/SKILL.md`](skills/acuens-sh/SKILL.md)；内部结构见
[`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md)。

## 在 C 里使用

```c
#include "acuens_sh.h"

ash_shell *sh;
ash_io io;
ash_mem m = {0};
if (!ash_open(&sh, NULL)) {
    ash_io_memory(&io, &m); /* 两路输出都写进内存；也可以换成自己的函数 */
    ash_set_io(sh, &io);
    ash_set_var(sh, "dir", "src", 0);
    if (ash_eval(sh, "find \"$dir\" -name '*.c' | sort | head -n 3", ASH_NTS) == 0) puts(m.out);
    ash_mem_free(&m);
    ash_close(sh);
}
```

任意多个 Shell 可以并存，没有全局状态；进程的当前目录和环境变量从不改动。`ash_register_builtin` 可以加入自己的命令，
在管道里与其他命令一样使用。先链接 `libacuens_sh.a`，再链接 `libacuens_pack.a`（Linux 上另加 `-pthread`）。

## 构建与检查

`./build.sh deps` 按 `deps.lock` 获取 acuens/pack（或使用 `ACUENS_PACK_DIR` 指定的目录）并核对每个文件；`./build.sh`
依次构建、测试、跑基准、审计。测试包括：API、各项上限与恶意输入，2,500 处内存分配逐个失败，ASan、UBSan、LSan、TSan，
数千个参数经其他程序往返，GCC 与 Clang 对比，上面提到的脚本，gzip、zstd、哈希与其他实现互验，覆盖率引导的模糊测试
（`./build.sh fuzz DRIVER.c`）。审计包括：体积、导入、符号、源码、依赖、工作流、隐私、ARM64。支持 Linux、macOS、
Windows（MinGW-w64）上的 GCC 或 Clang。MIT 许可证。
