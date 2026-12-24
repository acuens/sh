# Acuens / sh

[English](README.md)

一个 POSIX Shell，带常用的 Bash 扩展，并内建近七十个工具：`find`、`grep`、`sed`、`awk`、`sort`、`cp`、`rm`、`diff`、
`xargs`、`tar`、`unzip`、`gzip`、`zstd`、`sha256sum` 以及构建脚本会用到的其余工具，另有 `rg` 和 `jq`。纯 C99 从零写成，
没有第三方库，不用 libm。单个文件约 400 KB（`acuens-sh`），同样的功能也是一个静态库（`libacuens_sh.a`）加一个头文件。
现有脚本可以直接在 Linux、macOS、Windows 上运行，不需要 MSYS2、Cygwin、BusyBox 或 WSL；在终端里，它不用任何配置就能
给出建议、着色和补全。

它从不调用 `fork()`。内建工具组成的管道在进程内运行，每一段一个线程，中间是内存环形缓冲；子 Shell 与 `$(...)`
是第二个上下文，在任何一方改动之前共享全部内容。Windows 上启动一个进程要好几毫秒，脚本慢不慢就差在这里：

| `find . -name '*.c' \| grep -v test \| sort \| wc -l`，1,000 个文件，Windows 11 | 中位数 |
| --- | ---: |
| MSYS2 Bash 5.3 加 GNU 工具，单次运行，含启动 | 约 100 ms |
| `acuens-sh`，单次运行，含启动 | 约 10 ms |
| 同一行在运行中的脚本里再次执行 | 约 1.1 ms |

* **语言**：完整的 POSIX Shell，加上带 `=~` 的 `[[ ]]`、`(( ))`、数组、`local`、`${x//a/b}`、`${x:1:2}`、`${x^^}`、
  `$'...'`、`<<<`、`<( )`、`{a,b}`、`{1..9}`、`set -euo pipefail`、`shopt -s nullglob`、`PIPESTATUS`，以及 EXIT、ERR、
  INT、TERM 上的 `trap`，还有别名和 `globstar`。不包含：关联数组、extglob、`mapfile`、协程、`select`。
* **工具**的输出与 GNU 逐字节一致，错误信息也一样：392 组脚本与 Debian 13 的 Bash、dash、coreutils、grep、sed、awk、tar、
  findutils、diffutils，以及 gawk、ripgrep、jq 对比（`awk`、`jq`、`rg` 比的是输出，出错时的措辞可能更短）。
* **在终端里**：根据历史给出建议，用颜色区分命令与打错的字，Tab 弹出菜单，^R 搜索，提示符显示分支与上次的退出码，
  `z` 直达常去的目录。详见下文。
* **给智能体和程序**：`--exec-json` 执行命令，并用一行 JSON 报告结果，输出量和时间都有上限。
* **适应 Windows**：UTF-8 文件名，任意长度的路径，`C:/x`、`C:\x`、`/c/x` 都认；含空格、引号、`\`、`%PATH%`、`&`
  的参数原样送达，批处理文件也不例外；脚本被中止时，它启动的程序以及这些程序的子进程一并结束。
* **不会卡死的正则**：`(a+)+b` 对五十个 `a` 只要微秒级。耗时最多是模式长度乘以文本长度。
* **运行不可信脚本**：`--restricted`（只能用只读的内建工具，外部程序须在名单里）、`--max-steps`，以及对嵌套深度、展开、
  管道、目录层数的上限；遇到指回上级的链接即停止深入；在库里还有完全不碰文件和程序的沙箱，以及可从其他线程调用的 `ash_cancel`。
* **哈希与压缩**（gzip、Zstandard、BLAKE3、CRC-32）来自 [acuens/pack](https://github.com/acuens/pack)，这是唯一的依赖，
  由 `deps.lock` 逐文件锁定；用 `-DASH_NO_PACK` 可以去掉它。

## 安装

从 [releases](https://github.com/acuens/sh/releases) 下载对应系统的文件，用 `SHA256SUMS.txt` 核对后直接运行，无需安装。
Windows 只需要 KERNEL32、ADVAPI32 与 UCRT，Linux 需要 glibc 2.34 或更新。macOS（12 或更新，Apple 芯片）若该版本没有
提供文件，用 `./build.sh build` 从源码构建。

## 使用

```sh
acuens-sh build.sh --release          # 脚本和它的参数
acuens-sh -c 'grep -rn TODO src | sort | head'
acuens-sh < script.sh
acuens-sh                             # 终端交互
acuens-sh --exec-json --timeout=5000 -c 'make -s' # {"schema":"acuens-sh-exec/1","exit_code":0,...}
acuens-sh --restricted --allow=git --max-steps=100000 -c 'git log --oneline | wc -l'
acuens-sh -c 'help grep'              # 有哪些内建命令、各有什么选项
acuens-sh --selftest
acuens-sh --bench
```

退出码就是脚本的退出码；语法错误或选项错误为 2，126 与 127 和其他 Shell 相同，`--max-steps` 用完为 124。没有内建的命令
到 `PATH` 里找；想用系统自带的版本，就给出路径：`"$(type -P grep)"`。与 Bash、GNU 的差别，以及怎样从程序或
智能体里使用它，见 [`skills/acuens-sh/SKILL.md`](skills/acuens-sh/SKILL.md)；内部结构见
[`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md)。

## 在终端里

以下功能第一次启动就有，Windows Terminal、旧版控制台和其他系统上都一样；`NO_COLOR=1` 去掉颜色，`TERM=dumb` 全部关闭。

| 按键 | 作用 |
| --- | --- |
| Right、End、^E | 接受灰色的建议；Alt+F、Ctrl+Right 只接受下一个词 |
| Up、Down | 历史中与已输入内容开头相同的行；^R 在全部历史里搜索 |
| Tab | 补全命令、文件、变量；候选不止一个时弹出菜单，用 Tab 和方向键选择 |
| ^A ^E ^B ^F，Alt+B Alt+F | 行首、行尾、前后一个字符、前后一个词 |
| ^U ^K ^W，Alt+D，^Y | 删到行首、删到行尾、删前一个词、删后一个词；粘回 |
| ^L、^C、^D | 清屏；放弃这一行；在空行上退出 |

单独输入 `..`、`src/` 等目录名就进入该目录；`z 片段` 进入名字含有这个片段、去得最多的目录。以空格开头的行不记入历史。
设置了 `$XDG_DATA_HOME` 时，历史存放在其中的 `acuens/history`，否则在 `~/.ash_history`（可用 `HISTFILE`、`HISTSIZE` 调整）。
`PS1`、`PS2`、`RPROMPT` 认识 `\u \h \w \W \$ \t \g`（分支）`\e \[ \]`，也会展开 `$(...)`。

**启动文件**：带 `-l` 时，以及在 Windows 上不带参数启动时，先读 `ROOT/etc/profile` 和 `~/.profile`；然后，在终端里或带
`-i` 时，读 `~/.ashrc`、`$XDG_CONFIG_HOME/acuens/shrc` 和 `$ENV`。脚本、`-c` 和管道一概不读。

**便携根目录**：程序放在 `ROOT/bin/`，旁边有 `ROOT/etc/profile` 或 `ROOT/opt/mingw64/bin` 时，就以 `ROOT` 为家：`HOME` 是
`ROOT/home/$USER`（`ACUENS_HOME_MODE=host` 则用系统的主目录，`HOST_HOME` 始终指向它），XDG 各目录与 `TMPDIR` 都在其中；
Windows 上 `PATH` 重新生成，不带 MSYS2 留下的内容（`ACUENS_KEEP_ENV=1` 可保留）。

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
依次构建、测试、跑基准、审计。测试包括：API、各项上限与恶意输入，9,000 多处内存分配逐个失败，ASan、UBSan、LSan、TSan，
数千个参数经其他程序往返，GCC 与 Clang 对比，上面提到的脚本，gzip、zstd、哈希与其他实现互验，覆盖率引导的模糊测试
（`./build.sh fuzz DRIVER.c`）。审计包括：体积、导入、符号、源码、依赖、工作流、隐私、ARM64。支持 Linux、macOS、
Windows（MinGW-w64）上的 GCC 或 Clang。MIT 许可证。
