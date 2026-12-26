# VX-OS — Arduino UNO R4 WiFi 上的 32 位保护式多任务 Shell 操作系统

给 **Arduino UNO R4 WiFi**（Renesas RA4M1，Cortex-M4F 48MHz / 256KB Flash / 32KB SRAM）
写的一个 DOS 风格 shell 操作系统：指令行交互、自带 C 编译器、把 C 程序编译成
**32 位字节码**在虚拟机里跑，**VM 自带手写页式内存保护**实现多任务隔离，
可以直接操作引脚，还能**安装 / 卸载扩展库**。

整个内核是纯 C99、零依赖、可移植：**同一份内核代码**既能在 PC 上跑模拟器
（`port/host_main.c`），也能烧进板子（`port/arduino/`）。两者只差 14 个 `port_*` 函数。

```
VX:\>VER
VX-OS 0.9.10 32-bit protected-multitasking shell
built Dec 25 2026 00:56:47
target: Arduino UNO R4 WiFi (RA4M1, Cortex-M4F)  port: sim

VX:\>RUN HELLO2.C
[pid 2] HELLO2 started
second program on the VX disk
1 2 3 4 5
[pid 2 HELLO2] finished
```

**克隆下来就能跑**（不需要板子，Windows + PowerShell，需要 mingw gcc 在 PATH 上）：

```powershell
git clone https://github.com/lzyAA5A/vx-os.git
cd vx-os
.\build_host.ps1 -Tools     # 编译模拟器 _tmp\vxos.exe 和测试工具 _tmp\cctest.exe
.\run_tests.ps1             # 11 项回归测试，全绿
python tools\vxterm.py      # 打开终端 + 上传下载的图形界面（默认连模拟器）
```

连真板子：`python tools\vxterm.py --port COM8`（串口 115200）；烧写固件见第 10 节。

---

## 1. 为什么要「字节码 VM」而不是直接跑 ARM 机器码

- 板子上没有交叉编译器（也没有 32KB SRAM 之外的空间留给编译器后端）；
- 你要求的「VM 内存保护 + 多任务」正好就是 **VM 提供的隔离**：每个任务 64KB 虚拟地址空间、
  独立页表、页级权限位，越界/越权只会杀掉那个任务，内核与其它任务毫发无伤；
- 程序是位置无关的字节码映像（`.VX`），可以用 shell 自带编译器当场编译、当场运行，
  也可以存盘、可以当扩展库安装。

## 2. 内存保护（手写 MMU，不需要 MPU、不需要汇编）

```
虚拟地址 = 16 位（64KB）      页大小 = 1KB（10 位偏移）      虚拟页 = 64
物理内存 = VX_PHYS_PAGES 个 1KB 帧（板子上 6 帧，模拟器 12 帧；不够就换页，见 3.1）

struct vx_mmu { u16 pte[64]; }      /* pte = (帧号 << 4) | 权限位，0 = 未映射 */
                                                  权限位 PTE_R=1  PTE_W=2  PTE_X=4
```

每个虚拟页的布局（同一套地址空间模板，进程之间物理帧互不相交）：

| 区段 | 虚拟地址 | 页数 | 权限 | 说明 |
|------|----------|------|------|------|
| code | `0x0000` | 4 | R+X | 代码。**写它 → 触发保护异常** |
| rodata | `0x1000` | 2 | R | 字符串常量。不可写、**不可执行** |
| data/bss | `0x1800` | 4 | R+W | 全局变量 |
| heap | `0x2800` | 52 | R+W | 按需映射（`mem_alloc`），未映射即访问 → 异常 |
| stack | `0xF800` | 2 | R+W | 栈顶 `0x10000`，向下增长，栈溢出也会撞到未映射页 |

关键实现点（`src/vm.c`）：

- **所有**访存都过 `xlate(mmu, va, kind, vm)`：取指、load、store、push、pop，一处都绕不过；
- 失败不写内存，而是抛 trap，由调度器把该任务 `finish()` 掉并打印
  `[pid N NAME] TRAPPED: <原因> at 0x<地址> pc=0x<pc>`；
- **W^X 由软件强制**：代码页不可写、数据页不可执行，不需要 MPU、不需要特权级；
- 跨页访问（一个字一半在前一页一半在后一页）会被 `xlate_range` 拆开逐页校验。

实机验证（`tests/t_fault.c`、`tests/t_readfault.c` 的模拟器输出）：

```
[pid 2 test] TRAPPED: write to read-only page at 0x00000000 pc=0x0000001D
[pid 2 test] killed by the MMU
[pid 2 test] TRAPPED: read from unmapped page at 0x00003000 pc=0x0000001C
[pid 2 test] killed by the MMU
```

## 3. 多任务

- **没有汇编上下文切换**：内核是单线程的大循环，`sched_step()` 调用
  `vx_exec(vm, mmu, VX_QUANTUM)` 跑当前任务 **1200 条 VM 指令**就返回；
  「切换」= 停下来换下一个 `struct vx_proc`（16 个寄存器 + pc + flags），天然抢占；
- 轮转调度（round-robin），任务状态：`ready / running / sleep / wait / zombie`；
- `sleep_ms()` 进入 `sleep` 态，按 `port_time_ms()` 唤醒；
- **扩展库是一个隐藏任务**：它有自己的页表/地址空间，被调用时做**嵌套同步执行**
  （保存调用者 VM、换成本模块 VM、限时 40 万条指令、递归深度上限 3），
  返回后再切回来 —— 所以库里的野指针也只杀调用它的任务；
- 栈、堆、代码页都是任务私有的物理帧，任务结束后帧还给页池（`MEM` 可看余量）。
- **换页（swap）**：物理帧不够时，可以把某个任务的一整页 1KB 换到磁盘上，
  腾出帧给别人用；那个任务下次碰到这页时，在**翻译阶段**（`xlate()`）自动换回来。
  见下面第 3.1 节。

### 3.1 手写 swap：把页换到磁盘块上

板子只有 6 个 1KB 物理帧（模拟器 12 个），一个任务光「代码 + 数据 + 栈」就要 3 帧，
再 `mem_alloc` 点堆就没了。所以加了一层换页 —— 全部在软件里，没有 DMA、没有硬件页表：

- **换页位**：页表项本来是 `(帧号 << 4) | 权限`。现在 `0x8000` 位表示「这页在磁盘上」，
  位 8..11 存**换页槽号**，权限位原样保留：
  `PTE_SWAP_PTE(slot, rights)`。这样 `xlate()` 只要多一个判断：
  `PTE_IS_SWAPPED(pte) → vx_swap_in()`，换回来就重读页表项继续访问；换不回来才真的
  报异常。任务本身完全不知道自己在被换进换出。
- **换页区就是文件系统的块**：一页 = **8 个 128B 块**（不够就现分配，**不要求连续**）。
  这些块在 FS 位图里标记为已用，但不属于任何文件段，所以 `DIR` 看不到、文件也长不进去。
  `SWAP 3` 划 3 页，`SWAP 0` 还回去（`filesystem: x / 7168 bytes in use` 会跟着变）。
- **换出策略**（简单、可预测，没有 LRU/时钟）：
  优先换 **sleep / wait** 状态任务的页，其次 ready，**绝不换当前正在跑的那个任务**；
  同一档里取 `(pid, 虚页号)` 最小的。
- **一个槽必须空着**：换入一页需要先腾出帧，而腾帧要往 swap 写 —— 如果 swap 全满就
  死锁（实测：任务直接 Trap）。所以换出时始终留 1 个空槽，代价是 `SWAP n` 实际
  一次能用 `n-1` 页，`SWAP n` 的输出会写明这一点。
- **掉电 / 重启**：换出去的内容随复位作废，但**预留的块要还**。预留表存在
  FS 元数据里（`struct vx_swaprec`），开机时 `swap_init()` 把上次预留的块全部释放
  —— 早期版本只在 RAM 里记，重启一次就永久漏掉 2KB。

实机实测（`COM8`，6 帧，`SWAP 3`，两个各要 2 页堆的任务）：

```
VX:\>SWAP
swap slots: 3 (3072 bytes of disk)
pages out:  0
pushed out: 14  pulled back: 14
frames:     6 x 1KB, 6 free
```

`14 pushed / 14 pulled back` 就是换出又换回的往返次数；两个任务都算对了自己的和
（`p1 sum 15` / `p2 sum 30`）。代价说清楚：**一次换页 = 一次 data flash 整块擦写
（约 5~10ms）**，所以 swap 是拿速度换容量，还消耗擦写寿命 —— 因此**默认关闭**，
要用自己开。


`PS` 的实机（模拟器）输出：

```
VX:\>PS
 PID  STATE    NAME       PC         STEPS
    2  sleep   TICK       0x00000074  66
    3  ready   BLINK      0x00000024  9600
ticks: 9  quantum: 1200
```

## 4. 自带 C 编译器（板上编译，当场运行）

`src/cc.c` 是一个单趟 C 子集编译器，直接产出 `.VX` 字节码映像：

```c
/* 支持：int / char / void、指针、数组、struct（. 和 ->）、函数最多 4 个参数、
   递归、if/else、while、for、break/continue、return、sizeof、强制类型转换、
   + - * / % & | ^ << >> 与比较/逻辑运算符、复合赋值、a++ / ++a / a-- / --a、
   #define NAME <数字>、extern 声明（绑定到本地库或已安装的扩展库）、
   字符串常量、全局常量初值。 */
```

本地库函数也**不必写 `extern`**：调用的名字如果在本地库里存在，编译器当场就把它
绑定上去（`SUM += sqr(i)` 式随手写法也能过）。写 `extern` 仍然可以，且能让返回类型
按你声明的来。

链接方式：源里的 `extern` 声明在映像里留下「符号名 + 待填指令字」，
加载器（`proc_load`）在装入时把 `SYS imm` 的立即数改成对应本地函数的槽位号，
符号找不到就拒绝加载 —— 这既是链接，也是扩展库能「插拔」的机制。

```
VX:\>CC HELLO2.C
compiled: HELLO2.VX  508 bytes
VX:\>RUN HELLO2.C
```

调用约定：C 函数**参数自左向右压栈**（所以第 i 个参数在 `[fp + 8 + 4*(n-1-i)]`，
被调用者无需搬参数）；本地库函数参数走 `r1..r4`；两种 ABI 由内核在
调用扩展库时桥接（按导出表里的参数个数铺栈）。

## 5. 扩展库（installable extension libraries）

扩展库 = 带导出表的字节码映像（`.EXT`）。安装后，它的函数**成为本地库的新槽位**，
其它 C 程序只要 `extern` 声明就能调用；卸载后立刻不能再链接。

```
VX:\>COPY CON MATH.C
int add3(int a, int b, int c) { return a + b + c; }
int mul(int a, int b) { return a * b; }
int sqr(int x) { return x * x; }
.
VX:\>EXT BUILD MATH.C
extension installed: MATH
VX:\>EXT LIST
  MATH  (pid 2)  exports: add3, mul, sqr, gcd
VX:\>API
  ...
  add3   [extension]
  mul   [extension]
  sqr   [extension]
VX:\>RUN USEMATH.C
sqr(7) = 49
add3(1,2,3) = 6
gcd(1071,462) = 21
VX:\>EXT DEL MATH
extension unloaded: MATH
VX:\>RUN USEMATH.C
error: program calls an unknown library function
```

导出规则：模块里**所有非 static、非 extern、非 main 的函数**自动导出（最多 8 个），
导出表带参数个数（内核靠它把 `r1..r4` 的实参铺到模块的栈上）。

## 6. 文件系统

DOS 风味的极小文件系统（`src/fs.c`）：8.3 大写文件名、支持目录树、连续区段分配。

- 元数据 1KB 放 RAM（`struct vx_fsmeta`），文件数据放**后备存储**：
  板子上是 RA4M1 的 8KB data flash（`EEPROM` 库，逐字节比较只写变化），
  模拟器里是 `vxstore.img`；共 56 × 128B = **7KB** 数据区、24 个目录项；
- 后备存储的布局：**前 1024 字节是元数据，后面才是 24 个数据块**，所以
  `VX_STORE_SIZE = 1024 + 24*128 = 4096`。文件按 128B 块分配，因此
  「文件大小」和「占用的块数」不是一回事（535 字节的文件占 5 块 = 640 字节）；
- 追加写不复制文件：区段能就地长就长（`fs_append_file`），所以 `COPY CON` 打文件进去
  不需要额外缓冲；
- `VXAUTO.BAT` 开机自动执行（`;` / `:` 开头是注释）——写个启动脚本就能开机自动亮灯。
  文件是**逐字节流式读**的，没有长度上限（早期版本把它塞进 96 字节的控制台行缓冲，
  超过四行的脚本被默默截断 —— 一个 swap 演示就是这样只跑了一半）；注意它跑在
  `os_init()` 里，**那时调度器还没启动**，所以脚本里的 `SLEEP` 不会让后台任务跑起来，
  要看任务并行得回到命令行。

## 7. 指令参考（`HELP`）

| 指令 | 作用 |
|------|------|
| `DIR [路径]` | 列目录（`DIR /M` = 每行 `名字 大小 F\|D`，给上位机软件用） |
| `PUT <文件>` | **从电脑接收一个文件**（XMODEM-CRC，128 字节块） |
| `GET <文件>` | **把文件发给电脑**（同一协议，反方向） |
| `CD <目录>` / `MD <目录>` / `RD <目录>` | 换目录 / 建 / 删（`CD` 单独用显示当前路径） |
| `TYPE <文件>` | 查看文本文件 |
| `COPY <a> <b>` / `REN <a> <b>` / `DEL <文件>` | 复制 / 改名 / 删除 |
| `COPY CON <文件>` | **从键盘录入文本文件**，单独一行 `.` 结束（DOS 老手法） |
| `ECHO <文本>` | 打印 |
| `CC <f.c> [out.vx]` | 编译成 `.VX` 映像存盘 |
| `RUN <file>` | 前台运行：`.C` 会**当场编译**，也可直接跑 `.VX` |
| `START <file>` | 后台运行，shell 继续可用（多任务） |
| `PS` / `KILL <pid>` | 看任务 / 杀任务 |
| `MEM` | 虚拟内存布局、物理帧余量、映射页数、文件系统用量，以及**原生栈余量 / 已用峰值 / 当前 SP / 开机秒数**（见 12.1） |
| `SWAP [pages]` | **开 / 关换页区**：`SWAP 3` 从磁盘划 3 页（每页 8 个 128B 块）给换页用，`SWAP 0` 还回去，`SWAP` 单独用看计数 |
| `PIN <n> [IN\|OUT\|UP\|ON\|OFF\|PWM <v>]` | 数字引脚；`PIN <n>` 单独用 = 读电平 |
| `AR <n>` / `AW <n> <v>` / `TONE <n> <hz> [ms]` / `PINS` | 模拟读 / 模拟写 / 方波 |
| `I2C [bus]` | 扫 I2C 总线（`0` = A4/A5，`1` = Qwiic），列出应答地址并猜器件名 |
| `OLED [CLS \| <行> <文字> \| <文字>]` | SSD1306 0.96" 屏：无参数看状态、`CLS` 清屏、`OLED 3 TEXT` 写第 3 行、`OLED 文字` 滚屏 |
| `DHT [pin]` | 读 DHT22（默认 7 号脚）：温度 + 湿度，校验和不过会明确报错 |
| `RTC` / `RTC SET YYYY-MM-DD HH:MM:SS` | 读 / 写 SD2405 实时时钟（I2C `0x32`），顺带打印星期；日历没设过会直接说明 |
| `EXT [LIST\|BUILD <f.c> [name]\|INSTALL <f.ext> [name]\|DEL <name>]` | 扩展库管理 |
| `API` | 列出本地库（C 程序可 `extern` 的全部函数） |
| `TIME` / `SLEEP <ms>` | 运行时长 / shell 暂停 |
| `VER` / `CLS` / `HELP` / `FORMAT YES` / `REBOOT` | 版本 / 清屏 / 帮助 / 格式化 / 重启 |

命令名和文件名都不区分大小写（DOS 风格），C 源码里的标识符**区分大小写**。

## 8. 上位机软件（终端 + 上传/下载文件）

板子的文件系统只有 7 KB，`COPY CON` 手敲程序太累；所以配了一套电脑端工具，
让「写 C 程序 → 上传 → 板上编译运行」变成一句话。

### 8.1 图形界面 `tools\vxterm.py`（tkinter，Python 自带，不用装东西）

```powershell
.\vxterm.cmd                                    # 推荐：自动挑一个装了 pyserial 的 Python
.\vxterm.cmd --sim                              # 先连 PC 仿真器试（板子没刷也能用）
.\vxterm.cmd --port COM8                        # 连真板子（USB 串口, 默认 115200）
python tools\vxterm.py --port COM8 # 等价的直接调用（见下面「pyserial」一节）
```

> **`pyserial` 与「No module named 'serial'」**
> 界面本身只用标准库 tkinter；**只有串口模式**需要 `pyserial`（仿真器模式不需要）。
> 这台机器上有 3 个 Python，只有 `Python310` 装了 pyserial，`3.12` / `3.13` 都没装 ——
> 直接双击 `vxterm.py` 会用 Windows 关联的那个（常见是 3.13），于是弹
> `No module named 'serial'`。
> 现在有两种解法：
> 1. `.\vxterm.cmd` —— 启动器先 `import serial` 试一遍，找到能用的解释器再启动界面；
> 2. 在窗口里就算点错了也只是弹一个提示，选「确定」后会**自动用装了 pyserial 的
>    那个解释器重新开一个窗口并直接连上**（`vxterm.App.reexec_for_pyserial()`）。
> 想彻底装好：`python -m pip install pyserial`。命令行 `vxcli.py` 在没有 pyserial 时
> 会把上面这些做法原样打印出来。

窗口里有什么：

- **上面**：连接方式（`sim` 仿真器 / `serial` 串口）、端口、波特率、连接/断开、
  **`复位设备`**、状态。
- **左边**：终端。和板子上看到的完全一样（VT100 清屏码会被吃掉，不显示乱码）。
- **右边**：设备文件列表（`DIR /M` 解析来的），**双击一行就开始下载**；
  下面三个按钮：`刷新` / `上传到设备…` / `下载到本机…`。
- **底部**：命令输入框（回车发送，↑↓ 翻历史，`Ctrl-C` 往设备发 0x03），
  以及传输进度条。

上传/下载是**点按钮**触发的：软件自己替你在设备上敲 `PUT 文件名` / `GET 文件名`，
所以不用先手动输入命令、也不会出现「命令还没输完数据就到了」的时序问题。

#### 「点了连接，却什么都没收到」怎么办

这个现象在真板子上出现过，原因不在 GUI：**板子当时停在 SAM-BA bootloader 里**，
而 bootloader 在串口上是完全静默的。为什么会进去：

- ESP32 USB 桥把 CDC 的**波特率**转发给 RA4M1 的 UART，并且规定
  「1200 bps = 复位敲门（连敲两次）、2400 bps = 进 ROM DFU」
  （`UNOR4USBBridge.ino` 的 `ARDUINO_USB_CDC_LINE_CODING_EVENT`）。
  所以**不要用 1200/2400 打开这个串口**——`tools\vxlink.py` 现在直接拒绝这两个波特率。
- 片内 bootloader 有个「双击魔数」：非上电复位时它把 `0x07738135` 写进
  `R_SYSTEM->VBTBKR[0]` 再跳应用；如果下一次复位时魔数还在，它就留在 SAM-BA 里等
  `bossac`。两次复位挨得太近（或者程序自己复位）就会这样。

GUI 现在不再假装连上了：

1. 连接时先 `sync()` 跟设备对话；**收不到任何字节就报错**，并写清楚原因。
2. 上面那个 **`复位设备`** 按钮就是解药：它先以 230400 打开串口发 `K#`
   （bootloader 的 `NVIC_SystemReset` 命令），**同一个句柄**立刻切到 115200 读回
   banner —— 板子就回到 VX-OS 了。命令行里等价于
   `python tools\vxcli.py --port COM8 --wake list`。

> 两个踩过的坑（都写在 `vxlink.wake_device()` 的注释里）：
> Windows 按端口缓存波特率，**用端口当前已有的波特率去打开不会触发
> `SET_LINE_CODING`**，桥就还停在旧速率上，bootloader 什么都听不见 ——
> 所以要先以中性速率（38400）打开再切 230400；`K#` 还要重试几次（第一包可能
> 正好落在桥换速率的瞬间）。

### 8.2 命令行 `tools\vxcli.py`（同样的事，可用脚本批量做）

```powershell
python tools\vxcli.py --sim dir                    # 列目录（人看）
python tools\vxcli.py --sim list                   # 列目录（机器可读）
python tools\vxcli.py --sim put ..\tests\t_ctrl.c  # 上传
python tools\vxcli.py --sim get T_CTRL.C out.c     # 下载
python tools\vxcli.py --sim cmd "RUN T_CTRL.C"     # 敲一条命令并打印输出
python tools\vxcli.py --sim term                   # 交互终端（Ctrl-] 退出）
python tools\vxcli.py --port COM8 put blink.c      # 同一套命令，换成串口
python tools\vxcli.py --port COM8 --wake list      # 板子卡在 bootloader 时先唤醒再干活
python tools\vxcli.py --port COM8 settime          # 把电脑的时间写进板子上的 SD2405 RTC
```

串口模式下如果设备一个字节都不回，`vxcli` 会直接报
`COM8 answers nothing - the board is probably in its SAM-BA bootloader (silent)`，
而不是静默地打印空目录。

### 8.3 协议（自己实现，不依赖 rz/sz）

`include/vx_xfer.h` + `src/xfer.c`（设备端）与 `tools/vxlink.py`（电脑端）配对：

```
PUT <文件>   电脑 → 设备     设备打印 READY 并反复发 'C'，电脑逐块发送
GET <文件>   设备 → 电脑     设备打印 SENDING <n> bytes，电脑发 'C' 启动
```

- **XMODEM-CRC 帧**：`SOH | 块号 | 255-块号 | 128 字节 | CRC16 高 | CRC16 低`，
  多项式 `0x1021`、初值 0（就是老 XMODEM-CRC，自同步 —— 串口上残留的回显、
  提示符都会被自动跳过）。
- **第 0 块是头**：`"名字\0" + 十进制大小`。带着大小，设备才知道最后一个不满 128
  字节的块该写多少（不用猜 0x1A 填充）。
- **块长 = 文件系统块长**（128 B），所以一个数据包就是一次 `fs_append_file()`，
  不需要任何大缓冲区 —— 板子只有 32 KB SRAM。
- 出错重传 12 次；块号错乱/空间不够就回 `CAN` 中止；**中止时会删掉半成品文件**，
  小盘上不留垃圾。
- 传输期间 shell 独占：别的任务暂停、控制台不回显，字节流不会被污染。

### 8.4 自测（不需要人看着）

```powershell
.\build_host.ps1 -Tools       # 先建 _tmp\vxos.exe 和 _tmp\cctest.exe，测试要用（见第 10 节）
.\run_tests.ps1               # 12 项：5 个 C 程序（含深层嵌套 t_ctrl/s5_deep）+ 7 个整段会话
                              # （文件系统 / 多任务 / 扩展库 / 换页 / I2C-OLED-DHT / C 程序驱动外设
                              #   / RTC 走秒与 RTC SET 与 rtc_now()）
python tools\test_xfer.py     # 13 项：文本/二进制/单字节/1.4KB 随机 往返字节一致,
                              # 超限被拒, 上传 C 源码→板上编译→运行, 上传建扩展库, 掉电重连仍在
python tools\probe_gui.py     # 6 项：真开一次窗口, 连接→终端有输出→列表→上传→下载
python tools\unor4_xfer_test.py COM8   # 同一套检查跑在真板上（8 项, 串口 115200）
python tools\probe_gui_nopyserial.py COM8  # 用没装 pyserial 的解释器跑（如 Python313）:
                                                   # 应打印「改用 Python310 重新打开」的命令
```

真板实测（`COM8`，2026-12）：`VER` 应答 / `DIR` 列出 `HELLO.C` /
上传 `SUM20.C` → `CC`（板上编译）→ `RUN` 打印 `sum 1..20 = 210` /
下载回读 240 字节一致 / 900 字节二进制往返一致 —— **8/8 通过**。
`RUN HELLO.C` 在板上输出 `hello from the 32-bit VM` + `0 1 2 3 4 5`。

真板 GUI 实测（`python tools\probe_gui_serial.py COM8`）：真开一次窗口、
点连接 → 终端里出现 prompt 和 `DIR /M` 输出、右侧列表拿到 `HELLO.C 535` ——
也就是「连不上设备」那个问题在这个版本里已经复现不了。

## 9. 本地库（C 程序可调用的 37 个函数，`API` 可列）

```
con_putc(c)  con_write(s)  con_writeint(n)  con_writehex(n)  con_writeln()
con_getc()   time_ms()     sleep_ms(ms)     exit(code)       yield()      pid()
gpio_mode(pin, mode)   gpio_write(pin, v)   gpio_read(pin)
gpio_analog_read(pin)  gpio_analog_write(pin, v)  gpio_tone(pin, hz, ms)  gpio_count()
oled_text(row, s)   oled_clear()   oled_rows()
dht_temp(pin)       dht_hum(pin)   rtc_now(buf)
mem_alloc(bytes)   mem_free_pages()
fs_size(path)  fs_read(path, buf, len)  fs_write(path, buf, len)  fs_del(path)
str_len(s)  str_cmp(a, b)  str_copy(dst, src)  str_cat(dst, src)
ext_has(name)   rand()   kill(pid)
```

`pin` 就是丝印号：`0..21`（`A0..A5` 就是 `14..19`）。

`oled_text(row, s)` 写第 `row` 行（`0..7`，每行 21 个字符，小写自动转大写），
只重画那一页（128 字节 I2C + 控制字节，400 kHz 下约 3 ms）。
`dht_temp(pin)` / `dht_hum(pin)` 返回**十分之一**单位（`206` = 20.6 °C，`312` = 31.2 %RH），
失败时返回 `-9999` / `-1`；两个函数共用同一次采样（传感器 2 秒才能采一次），
所以连着调用拿到的是**同一批数据**。
`rtc_now(buf)` 把实时时钟写成 `"YYYY-MM-DD HH:MM:SS"`（19 个字符 + NUL）放进你的缓冲区，
返回 `0` = 成功、`-1` = 总线上没有时钟、`-2` = 时钟在但日历从没设过（新芯片的年份是 `0xFF`）。

## 9.1 外接设备：0.96" OLED（I2C）+ DHT22（7 号脚）

真板子上的实测接线与验证（`I2C` / `OLED` / `DHT` 三条命令输出）：

```
VX:\>I2C
scanning I2C bus 0 (A4/A5, SDA 18, SCL 19)
  device at 0x3C  (SSD1306 OLED)
1 device(s)

VX:\>DHT
DHT22 pin 7: 19.6 C, 34.0 %RH
```

- **OLED**：常见 0.96" 128x64 SSD1306 模块，接 **A4 = SDA(18) / A5 = SCL(19)**，模块上电 3.3V。
  驱动自己发 SSD1306 初始化序列（电荷泵、水平寻址、COM 反扫），地址自动试 `0x3C` / `0x3D`。
  Qwiic 座子是另一条总线（`I2C 1`），本机实测没东西应答。
- **DHT22**：数据脚接 **7 号脚**，模块自带 10k 上拉即可（驱动内部开了 `INPUT_PULLUP` 兜底）。
  时序在原子里做：拉低 3 ms → 放开 → 等 80 µs + 80 µs 应答 → 逐位量高电平宽度
  （27 µs = 0，70 µs = 1）。这段必须微秒级，所以用 **DWT 周期计数器**（48 MHz = 48 周期/µs）
  并在 5 ms 窗口内关中断；如果 DWT 不可用会自动退回 `micros()`。
  校验和、负数符号位、量程合理性都在 `src/dht.c` 里查，异常会回报 `checksum mismatch`
  之类的具体原因而不是给个假数字。
- **一块 C 程序（VM 任务里）也能干同样的事**——`dht_temp(7)` / `oled_text(0, "...")`
  就是普通本地函数调用，硬件细节全在原生层，任务依然碰不到引脚寄存器：

```
VX:\>CC IO.C
compiled: IO.VX  932 bytes
VX:\>RUN IO.C
[pid 2] IO started
temp10=206 hum10=312
[pid 2 IO] finished
```

- **固件成本**：加这两个驱动（含 Wire 库的 3 个 255 字节缓冲）后，
  板子固件 `114000 B`（43% flash）、静态 RAM `28328 B`（86%），
  本地栈实测峰值 640 B / 2944 B。
- **PC 模拟器里也能测**：`port_i2c_*` 假装应答 `0x3C` 并**保留显存内容**，
  `VX_OLEDDUMP=<文件>` 会把屏幕导成 128x64 的 ASCII 点阵图（`#`/`.`），
  所以字形、翻页、滚屏都能在没有屏幕的机器上验；`port_dht_raw` 返回固定
  `30.0 %RH / 20.0 °C` 且实时算校验和，驱动里的查表与缩放真的跑过了。

## 9.2 外接设备：SD2405 实时时钟（I2C `0x32`）

DFRobot Gravity SD2405 RTC 挂在同一条 I2C 上（A4/A5），地址 **`0x32`**。
真板子上一条命令就认出来了，`RTC` 读出来的是这个：

```
VX:\>I2C
scanning I2C bus 0 (A4/A5, SDA 18, SCL 19)
  device at 0x32  (SD2405 RTC)
  device at 0x3C  (SSD1306 OLED)
2 device(s)

VX:\>RTC
RTC SD2405AL at 0x32: 0000-10-00 10:06:56  (calendar never set - RTC SET YYYY-MM-DD HH:MM:SS)

VX:\>RTC SET 2026-12-27 00:30:00
RTC set: 2026-12-27 00:30:00

VX:\>RTC
RTC SD2405AL at 0x32: 2026-12-27 00:30:00  Sun
```

寄存器表（和 Linux 的 `drivers/rtc/rtc-sd2405al.c` 一致）：
`0x00` 秒、`0x01` 分、`0x02` 时（**bit7 = 24 小时制**，12 小时制时 bit5 = PM）、
`0x03` 星期、`0x04` 日、`0x05` 月、`0x06` 年，**全是 BCD**；
`0x0F` 的 bit7/bit2 是 `WRTC3/WRTC2`、`0x10` 的 bit7 是 `WRTC1`；`0x14..0x1F` 是通用 RAM（不是时钟，读出来是乱值）。

- **读**：先写寄存器指针 `0x00`，再连读 7 个字节，一条事务搞定。
- **写**：这芯片挑顺序——先置 `WRTC1`，再置 `WRTC2|WRTC3`，否则写进去的字节被直接忽略；
  写完 7 个日历寄存器后要清 `TTF`（`0x12`），再按相反顺序关掉写允许。
  `src/rtc.c` 的 `rtc_reg_modify()` 就是干这个的读改写（相当于 `regmap_update_bits()`），
  星期由 `rtc_day_of_week()`（Sakamoto 算法）自己算，不用你填。
- **踩过的坑（实测，值得单独写一条）：这颗芯片的寄存器指针只对「写」有效，读永远从 `0x00` 开始。**
  写指针 `0x0F` 再读 1 个字节，拿到的其实是**秒**寄存器；读 4 个字节拿到的就是 秒/分/时/星期。
  于是「读改写 `CTR1`」会把秒的值当成控制寄存器的旧值写回去（实测写入 `0x50` 落在 `CTR1` 上），
  结果两个症状同时出现：**时钟跑到约 1.7–2 倍速**（PC 走 6 分钟，它走 10 分钟），
  随后 **`RTC SET` 直接被拒**（串口报 `error: RTC did not accept the time (no answer at 0x32)`，
  而 `RTC` 读还正常）。
  修法：`rtc_reg_modify()` 改成「从 `0x00` 连读 `reg+1` 个字节再从里面取那一字节」。
  硬件探针（`_tmp\rtc3\`，设置完用 `millis()` 对表）证明修好后 `0x00`→`0x20` 正好 20 秒走 20 秒。
  PC 模拟器的假 RTC 也照这个脾气改了（读到的一律按从 `0x00` 开始），这样这种 bug 先在模拟器里翻车。
- **把电脑时间写进去**：`python tools\vxcli.py --port COM8 settime`（发 `RTC SET <本机时间>` 再读回校验）。
  实测写进去后 `RTC` 与 PC 同一秒对表，隔 100 秒再看仍然零漂移。
- **「总是慢一秒」是怎么回事**：芯片只存整秒，写进去的瞬间它的亚秒计数器归零，
  所以「读本机时间 → 发命令」这种朴素写法必然落在半秒到一秒之后（上传/编译要时间，肉眼就是慢一秒）。
  `settime` 现在先量一次命令往返时间（实测 21 ms），然后**等到「整秒前一程延迟」那一刻再发**，
  发过去的正好是那一刻的整秒。校验办法（`python tools\align_check.py COM8 60`，连续轮询）：每 40 ms 读一次 `RTC`，
  看它的秒在哪一刻跳——

```
pc 00:59:49.974   rtc 49
pc 00:59:50.005   rtc 50     <- 与 PC 的整秒只差几毫秒
pc 00:59:50.042   rtc 50
...
rollover seen at pc 01:00:09.008 -> rtc now on 9, pc second is 9   <- 同一秒
```

  六个跳秒点全部落在 PC 的同一秒内（受 40 ms 轮询间隔限制），误差在 ±30 ms 量级，屏幕上已经看不出差别。
- **新芯片的坑**：出厂/掉电后它把年份写成 `0xFF`、日写成 `0x00`，秒却在正常走
  （实测 `10:06:56` 一直在跳）。所以 `rtc_valid()` 会检查年份 `<= 99`、月 1..12、日 1..31，
  不合法就明确打印「calendar never set」，而不是给你一个 `20165-10-0` 这种鬼日期。
- **主控复位后照走**（实测）：设好时间后 `REBOOT` 重启主控，`RTC` 读回来还是对的
  （`00:30:21` → 重启 → `00:30:35`，而 `MEM` 里的 `uptime` 已经归零），说明走时跟主控复位无关。
  注意：`REBOOT` 是 `NVIC_SystemReset`，不断模块供电，所以**还不能证明后备电池在掉电后能保住时间** ——
  真要验得拔 USB 再插回来；这一步没做。
- **VM 任务里也能读**：`rtc_now(buf)` 是本地库函数，`tests\demo_clock.c` 就是
  每秒把时间刷到 OLED 上（板上实测 666 字节源码 → `1244` 字节镜像）：

```
VX:\>RUN CLOCK.C
[pid 2] CLOCK started
2026-12-27 00:30:21
clock demo done
[pid 2 CLOCK] finished
```

- **PC 模拟器里也能测**：`port\host_main.c` 的假 SD2405 保留 `0x00..0x1F` 一个寄存器文件，
  日历**真的会走**（按 `port_time_ms()` 推算进位），而且**遵守写允许位**——
  驱动要是忘了 `WRTC1/WRTC2/WRTC3` 的顺序，模拟器里一样写不进去。
  `tests\s9_rtc.txt` 就是拿这个跑 BCD 解码、走秒、`RTC SET` 和 `rtc_now()`。
- **成本**：固件 `114000 B`（43% flash），静态 RAM 还是 `28328 B`（86%，驱动一字节静态变量也没加）。

## 10. 构建与运行

### PC 模拟器（先在这里玩，功能与板子一致）

```powershell
.\build_host.ps1              # -> _tmp\vxos.exe
.\_tmp\vxos.exe               # 交互式 shell
.\_tmp\vxos.exe < script.txt  # 跑脚本（自动化测试）
.\build_host.ps1 -Tools       # -> _tmp\cctest.exe
.\_tmp\cctest.exe -r prog.c   # 直接编译并运行一个 .c（-d 反汇编，-m 当模块编）
```

模拟器里 GPIO 是内存镜像（`PIN 13 ON` 之后 `PIN 13` 读回 1），文件系统存到
`vxstore.img`，`TONE`/`PWM`/超时之类会打印出来。

### 板子（Arduino UNO R4 WiFi）

```powershell
# 一次性准备（工具链装在 _tmp\arduino15，不动 AppData）
$cli = '_tmp\arduino-cli\arduino-cli.exe'
$env:ARDUINO_DIRECTORIES_DATA = '_tmp\arduino15'
$env:ARDUINO_DIRECTORIES_USER = '_tmp\arduino15\user'
& $cli core install arduino:renesas_uno

.\build_arduino.ps1                    # 编译（自动把 src/*.c include/*.h 同步进 sketch）
.\build_arduino.ps1 -Upload -Port COM8 # 编译并烧写
```

构建细节：`vxos_r4.ino` + `vxport.cpp`（14 个 `port_*` 函数的 Arduino 实现）
+ 同步进来的内核 `.c`。默认 `-DVX_PHYS_PAGES=8 -DVX_STACK_PAGES=1`
（8KB 物理页池、每任务 1KB 栈 —— 板子 SRAM 只有 32KB）。

**实测构建结果**（`arduino:renesas_uno` 1.6.0 / arm-none-eabi-gcc 7.2.1）：

```
Sketch uses 114000 bytes (43%) of program storage space. Maximum is 262144 bytes.
Global variables use 28328 bytes (86%) of dynamic memory, leaving 4440 bytes for local variables.
```

（0.9.7 加了 OLED+DHT22 两个驱动和 Wire 库，静态 RAM 从 25504 涨到 28328 字节；
本地栈仍由 `vx_fsp.ld` 固定 3 KB，剩下的 1.5 KB 给 EEPROM 库的 1 KB 页缓冲和零头。）

为了把 8KB 抢回来，构建脚本做了两件事（都在 `build_arduino.ps1` 里）：

1. 压缩内核静态量：编译器映像 6KB→4.5KB、各符号表缩小、删掉 `fs_copy` 里那块
   3KB 的临时缓冲（改成 64 字节流式复制）；
2. 换掉板级链接脚本：官方 `fsp.ld` 给 `malloc` 预留了 8KB `.heap` 占位段
   （来自 `libfsp.a` 里启动对象的一个 `.heap` 输入段，`BSP_CFG_HEAP_BYTES=0x2000`）。
   VX-OS 一次 `malloc` 都不调用，所以 `port/arduino/vx_fsp.ld` 用
   `/DISCARD/ : { *(.heap) }` 把它丢掉，8KB 全给页池和栈；
   构建脚本用 `--build-property recipe.c.combine.pattern=...` 指到这份脚本。

串口控制台 115200 8N1（UNO R4 WiFi 的 USB 那头是 ESP32-S3 做桥，
串口监视器打开就能看到 `VX:\>` 提示符）。

### 烧写（已打通：SWD 塞魔数 → 串口 SAM-BA 写 → SWD 校验）

`arduino-cli upload` 在本机**不可用**，它走 `1200bps touch → bossac`：

```
Performing 1200-bps touch reset on serial port COM8
"…/bossac" -d --port=COM8 -U -e -w vxos_r4.ino.bin -R
Send auto-baud
No device found on COM8
```

原因查清了（读 `arduino-renesas-bootloader/src/main.c`）：RA4M1 的 bootloader 是
**「双点按」**机制——

```c
#define BOOT_DOUBLE_TAP_DATA (*((volatile uint32_t *) &R_SYSTEM->VBTBKR[0]))
#define DOUBLE_TAP_MAGIC     0x07738135
if (BOOT_DOUBLE_TAP_DATA == DOUBLE_TAP_MAGIC) { set_double_tap_data(0); goto bootloader; }
```

非上电复位时它把魔数写进 `VBTBKR[0]`（`0x4001E500`）；下一次复位时若魔数还在，
就停在 SAM-BA 等主机。桥固件（ESP32-S3，`UNOR4USBBridge.ino` 里 `baud == 1200` 那段）
本该连打两个 RST 脉冲触发它，在这块板子上没生效。

**所以不依赖它**，我们自己把魔数写进去。`tools\unor4_dfu.py`：

1. 经板载 CMSIS-DAP 走 SWD 连接（pyOCD，`target_override='cortex_m'`）；
2. `PRCR(0x4001E3FE)=0xA502` 解锁 → 写 `VBTBKR[0](0x4001E500)=0x07738135` → `PRCR=0xA500` 上锁；
3. 写 `AIRCR=0x05FA0004`（SYSRESETREQ）复位 → bootloader 看到魔数，**停在 SAM-BA**
   （实测：PC 落在 `0x000029xx`，且 bootloader 自己把 `VBTBKR[0]` 清零了）。

然后 `tools\unor4_flash.py` 走**串口**（经 ESP32 桥）用 SAM-BA 扩展协议写镜像。
两个必须知道的细节：

- **波特率固定 230400**（bootloader 里 `R_SCI_UART_BaudCalculate(230400, ...)`，
  源码注释写的 203400 是错的）；桥会把 CDC 的波特率同步给 RA4M1 的 UART。
- 命令以 `#` 结尾，**两个字段之间要有一个非十六进制分隔符**——源码用
  `strtoul(&command_buffer[1])` 与 `strtoul(&command_buffer[10])` 定位，
  所以是 `S%08X,%08X#`；写成 `S%08X%08X#` 会被当成一个数（踩过：整包写到了错误地址）。

| 命令 | 作用 |
| --- | --- |
| `V#` | 版本串 `Arduino Bootloader (SAM-BA extended) 2.0` |
| `S<bufoff>,<len>#` + 原始字节 | 收进 bootloader 的 RAM 缓冲 |
| `Y<copyoff>,00000000#` | 设置缓冲读偏移 |
| `Y<flashoff>,<len>#` | 擦（`0x4000+off` 2048 对齐时）+ 写，`flashoff` 相对 app 基址 0x4000 |
| `K#` | `NVIC_SystemReset()`，回到 app |

一条命令跑完全流程：

```powershell
.\build_arduino.ps1                    # 编译
.\flash_arduino.ps1 -Port COM8         # 进 bootloader → 写 → 校验 → 重启读 banner
```

`flash_arduino.ps1` 四步：`unor4_dfu.py`（SWD 进 bootloader）→ `unor4_flash.py`
（串口 230400，2KB 一块，约 17 秒写完 96KB）→ `unor4_verify_flash.py`
（**SWD 读回逐字节比对**，并确认 bootloader 区 15400 字节没被碰）→
`unor4_boot_app.py`（`K#` 重启后读 banner）。实测：

```
flashed 97712 bytes at 0x04000 in 17.9s
bootloader     : 15400 / 15400 bytes intact
compared       : 97712 bytes at 0x04000
identical      : 97712 / 97712
RESULT         : OK - image is in flash
VX-OS 0.9.10 32-bit protected-multitasking shell
```

掉电重启也正常：bootloader 检查 `flash[0x4000] & 0xFF000000 == 0x20000000`（app 的
初始栈指针在 SRAM 内）就跳过去，我们的镜像满足这一点。

**两个坑**（都在 `unor4_boot_app.py` 里踩过）：发完 `K#` 要**立刻把同一个串口切到
115200**，晚一步 banner（230400 发出）就丢了，现象是「连上了但一个字节都收不到」。

## 11. 源码地图

```
include/vx.h        全局类型、内存/任务/文件系统参数、port_* 接口（平台相关就这些函数）
include/vx_vm.h     ISA（61 条指令）、寄存器、MMU 结构、trap 原因
include/vx_img.h    .VX/.EXT 映像格式（头 + 代码 + 只读 + 数据 + 符号 + 待填表 + 导出表）
include/vx_sched.h  任务控制块、调度器、系统调用号
include/vx_fs.h     文件系统接口
include/vx_syslib.h 本地库表（48 个槽位，可被扩展库追加）
include/vx_cc.h     C 编译器接口      include/vx_ext.h  扩展库接口
include/vx_kern.h   输出/字符串/控制台行编辑/shell 接口
include/vx_dev.h    SSD1306 OLED + DHT22 + SD2405 RTC 驱动接口
include/vx_font.h   5x7 点阵字库（由 tools/gen_font.py 生成，勿手改）

src/vm.c      解释器 + 手写 MMU（xlate/trap/W^X/页池）
src/sched.c   映像加载、符号解析、轮转调度、休眠唤醒、trap 处理
src/fs.c      DOS 风味文件系统（8.3 / 目录 / 连续区段 / 就地追加）
src/syslib.c  37 个本地函数（控制台/时间/GPIO/OLED/DHT/内存/文件/字符串/扩展）
src/cc.c      C 子集编译器（词法 → 语法 → 代码生成 → 映像 + 导出表）
src/ext.c     扩展库：编译→安装→注册槽位→嵌套调用→卸载
src/kernel.c  输出助手、控制台行编辑、VXAUTO.BAT、os_init/os_poll 主循环
src/shell.c   DOS 风格命令解释器（含 COPY CON 录入、DIR /M、PUT/GET 派发、I2C/OLED/DHT）
src/xfer.c    文件传输设备端（XMODEM-CRC 收发，PUT/GET 的实现）
src/oled.c    SSD1306 驱动：初始化序列、文本格子、按页刷新（不需要 1KB 显存）
src/dht.c     DHT22 解码：校验和、符号位、量程检查、2 秒采样缓存
src/rtc.c     SD2405 时钟：BCD 解码、WRTC 写允许顺序、Sakamoto 星期、rtc_valid 日历校验
src/swap.c    手写换页（8 个磁盘块 = 1 页，抢占时把页挤出/拉回）

include/vx_xfer.h   上传/下载接口   tools/vxlink.py 同协议的电脑端

port/host_main.c        PC 模拟器 port 层（stdin/stdout、GetTickCount64、RAM GPIO、vxstore.img，
                        VX_PIPE=1 时用线程增量读 stdin，供上位机软件实时驱动）
port/arduino/vxos_r4.ino + vxport.cpp   板子 port 层（Serial、millis()、EEPROM、pinMode/digitalWrite…）
tools/cctest.c + port_stub.c             编译器/VM 台架（编译+运行+反汇编）
tools/vxterm.py   上位机图形界面（终端 + 上传/下载 + 设备文件列表）
tools/vxcli.py    上位机命令行（dir/list/put/get/cmd/term）
tools/vxlink.py   两端共用的链路层：串口/仿真器传输 + XMODEM-CRC + 会话
tools/test_xfer.py / probe_gui.py        传输与界面的自测脚本
tests/                                  测试程序与会话脚本
```

## 12. 已知边界（诚实交代）

- **物理内存是硬上限**：板子上 6 个 1KB 帧 = 6KB 可映射内存（模拟器默认 12 帧），
  超出靠 swap 换页顶上（`SWAP n`，但一次换页要 5~10ms 的 flash 擦写）。
  一个任务至少 1 页代码 + 1 页栈 = 2 帧，带字符串常量再加 1 页，
  所以板子上同时跑 2 个任务（或 1 个任务 + 1 个扩展库）就到顶了。
  `MEM` 会直接告诉你还剩几帧；`-DVX_PHYS_PAGES` 可调（内核静态量见下）。
- 编译器是 SRAM 大户（映像 4.5KB + 符号/待填/结构表约 3KB）。
  单程序上限：**768 条 VM 指令 / 384B 字符串常量 / 384B 全局数据 /
  12 个全局符号 / 56 次库调用 / 16 个函数 / 2 个 struct**，
  超过会报 `program too large`、`too many library calls` 一类编译错误。
- **源码文件上限 1023 字节**（`src/shell.c` 的 `g_src[1024]`，`CC` / `RUN` / `EXT BUILD`
  都从这儿读；`COPY CON` 录入受它限制）。**注释也算字节**。超了现在会明确报
  `error: source file too large for the compiler: X.C` + `it is 1373 bytes, the limit is 1023`，
  而不是像以前那样截断后丢出一句莫名其妙的
  `error: line 33: expected ) after arguments`（这就是踩过的坑）。
  试过把数组加到 2KB：FSP 立刻链不过 ——
  `heap arena below 1 KB - the EEPROM page cannot be allocated`，
  因为存储库每次读块都要 `new uint8_t[1024]` 拿它的 data flash 页缓冲，
  所以这 1KB 只能还回去（详见 12.1）。
- 板子上栈只有 3.1KB（90% RAM 已被静态量占用），所以编译器**括号嵌套深度**
  加了 16 层上限，别写那种一百层括号的表达式。
- 文件系统只有 **7KB** 数据区（56 × 128B，占满 RA4M1 的 8KB data flash）、24 个目录项 —— 够放几个 C 源文件和小映像，
  不是用来存数据的。写满会报 `disk full` 类错误。**上传单文件上限 = 当时的空闲字节数**
  （盘上有 `HELLO.C` 时约 2432 字节），超了设备会直接回
  `not enough room: N bytes needed, M free` 并中止。
- 传输是**独占**的：`PUT`/`GET` 执行期间别的任务不跑、控制台不回显（否则字节流会被
  打印内容搅乱）。所以别在 `START` 了打屏程序的同时做传输。
- 传输**没有超时自动放弃之外的保护**：线缆拔了会在 20~30 秒后报 `transfer timeout`。
- 上位机软件用 Python 标准库 tkinter 写界面；串口模式需要 `pyserial`（本机已装）。
  板子现在已经能刷进去（见第 10 节「烧写」），串口模式用
  `--port COM8 --baud 115200`；不刷板子也能试：`--sim` 连 PC 仿真器（同一份内核源码）。
- 板上的 4KB 存储是 RA4M1 的 data flash，**按 1KB 整块擦写**：`vxport.cpp` 用
  `veeprom` 的 `read_block` / `write_byte` / `write` 做批量，一次 `PUT` 的 128 字节
  约 5ms。**不要用 `EEPROM.update()` 逐字节写** —— 这个 core 的 `EERef::operator=`
  每写一个字节就擦写整个 1KB 块，实测 128 字节要 7 秒，上位机超时必然把传输拖崩。
  也因此该 Flash 有擦写寿命（万次量级），别把 `PUT` 当高频日志。
- C 子集有明确限制：函数最多 4 个参数、无浮点、无位域、无 `switch`、
  无指针算术的类型换算（`p+1` 对 `int*` 会按元素大小缩放，但对 `struct*` 不保证）、
  局部数组初始化只支持 `{...}` 常量列表、全局只支持数字常量初值。
- 编译器错误信息给出行号，但某些错误会连带报第二次（`cc_err` 会 `longjmp` 中止，
  恢复路径还在完善中）。
- 多任务没有优先级、没有互斥量/信号量：控制台输出可能两个任务交错。
- `EXT` 的模块导出上限 6 个函数、最多 3 个模块、本地库表 48 个槽位（37 个内建 +
  扩展库导出；`VX_MAX_NAT` 曾在省 RAM 时降到 40，结果模块只能装进 3 个导出、
  第 4 个**静默丢失** —— 已改回 48；`cctest -m` 现在会把导出表打出来，别再让这种
  事无声发生）、任务槽 4 个（`VX_MAX_MOD` / `VX_MAX_NAT` / `VX_MAX_PROC` 都可调大，
  代价是 SRAM）。
- 外设：只有 I2C 总线 0（A4/A5）上的 SSD1306；`I2C` 扫描只找 7 位地址 `0x08..0x77`；
  DHT22 采样间隔要 ≥2 秒（驱动缓存 2.1 秒，所以连着敲两次 `DHT` 会拿到同一份数值，
  这是传感器规格不是 bug）；OLED 是**只写**设备（I2C 读不回来），写成功只能靠 ACK
  判断，屏幕是否真的点亮还得看眼睛 —— 模拟器里 `VX_OLEDDUMP` 那个 128x64 点阵导出
  就是为了在没有屏幕的机器上验证字形与翻页。
- 编译器上限（`src/cc.c` 顶部的 `CC_MAX_*`，为省 SRAM 收过一次）：
  只读/数据各 352 字节、符号 12、补丁 48、函数 16、全局 10、局部 12、结构体 2（成员 6）、
  宏 8、前向调用 12、循环嵌套 3、**括号嵌套 8**。
  括号嵌套是直接吃**原生栈**的（每层约 270 字节），所以限到 8 而不是 16 ——
  一个格式怪异的表达式不该把板子带进 HardFault。
- **代码页比想象的窄**：一个程序的代码 = `ceil(指令数/256)` 页，而板子上只有 6 帧。
  带上字符串常量（只读页 1）+ 全局变量（数据页 1）+ 栈（1）之后只剩 **3 页代码 = 768 条指令**；
  只有**完全没有字符串常量**（`ro_len == 0`，文本用 `pc()` 逐字符画）才能用满 4 页。
  超过就是这个报错，不是编译器的 bug：
  `error: out of memory frames` / `every frame is mapped - KILL a task (PS), or reserve swap space with SWAP <pages> and try again`。
  `tests\demo_drift.c` 就是卡在这里（4 页代码 + 只读页 + 数据页 + 栈 = 7 帧 > 6 帧），
  最后把标题改成逐字符 `pc()` 画、`ro_len` 归零才挤进 6 帧。
  `MEM` 里的 `mapped pages` 就是当前任务实际占的帧数。
- **全局变量不能一行多个**：`int a,b,c;` 写全局只声明出第一个（报 `unknown identifier: b`），
  局部变量则可以这样写。空一格的事，但栽过。
- 之前那个 `error: line N: expected ) after arguments` 的坑（源码**没**超过 1023 字节也会出现）
  是**映像缓冲区溢出**：`CC_MAX_CODE` 曾按 `VX_CODE_PAGES*256` = 1024 条算，
  而 `g_img`（4096B）减去 48B 头只剩 1012 条，于是写到第 1013 条时把紧邻的 `g_tk`
  （当前 token）覆盖了 —— 报错位置和真正原因完全无关。
  现在 `CC_MAX_CODE = (CC_IMG_MAX - 48)/4`，且在组装映像前先算
  头+代码+只读+数据+符号+补丁+导出 的总长度，超了直接
  `error: image too large: shorten the program (fewer calls, less text)`。

### 12.1 原生栈：这块板子最容易踩的坑（已修）

RA4M1 有 32 KB SRAM，本固件的静态数据占了 28328 字节（约 27.6 KB）。硬件栈的大小**不是**
「剩下多少就有多少」，而是由链接脚本里的 `.stack` 段决定：

- 芯片上电后 `MSP` 取自向量表第 0 个字，而这个字是 **`startup.o` 里那个 1 KB
  数组的末尾地址**。原厂链接脚本的 `.stack` 段里只有这一个对象，所以**栈固定
  1 KB**，剩下的空间归 `malloc`。栈一旦超过 1 KB，就静默地写进堆（EEPROM 库
  正是从堆里 `new uint8_t[1024]` 拿它那一页 data flash 缓冲区），再往下就是
  `.bss` 里的全局变量 —— 症状是「莫名其妙重启/卡死」，不是干净的 fault。
- 修法：`port\arduino\vxport.cpp` 里放一个 `.stack.vxos` 段的 2 KB 数组，
  `port\arduino\vx_fsp.ld` 把 `.stack` 段抬到 3 KB 并**保持 `startup.o` 的对象
  在段尾**（这样向量表里的初始 SP 正好落在 `__StackTop`）。脚本里两条
  `ASSERT` 把这件事钉死：段大小必须等于 `VX_STACK_BYTES`，堆至少留 1 KB。
- `MEM` 现在会报真实占用（开机时把 `.stack` 段涂成 `0xA5`，之后数还剩多少没被
  改写）：

  ```
  native stack: 2304 bytes free, high-water 640 of 2944 used, sp 0x20007DC8
  uptime: 16s
  ```

  实测：刚启动 428 字节、跑一次最深括号嵌套的 `RUN`（`tests\s5_deep.c`）到
  **1800 字节**，3 KB 的栈还余 1.1 KB。若哪天 `MEM` 只剩几十字节，就调大
  `VX_STACK_ROOM`（同时把 `VX_STACK_BYTES` 改成 `0x400 + 它`）并相应砍静态数据。
- 顺带说明：`uptime` 那行的用处是**识别静默重启** —— 两次 `MEM` 的 uptime 不连续
  就说明板子复位过。
- 排查工具（都走 SWD，不需要串口）：
  `tools\unor4_fault_dump.py`（CFSR/HFSR/BFAR + 异常栈帧 + 地址反解到
  源行）、`unor4_backtrace.py`（扫栈、把候选返回地址反解成函数名）、
  `unor4_stack_scan.py`（直接看 0xA5 涂到哪）、`unor4_raw.py` /
  `unor4_seq.py`（不过滤地看串口原始输出，用来判断命令有没有把板子搞重启）。

## 13. 从零到亮灯：三分钟上手

**在电脑上写好，上传，板上跑**（推荐 —— 不用手敲）：

```
blink.c  (在电脑上随便用什么编辑器写)
    extern int  gpio_mode(int pin, int mode);
    extern int  gpio_write(int pin, int val);
    extern void sleep_ms(int ms);
    int main() {
        int i;
        gpio_mode(13, 1);
        for (i = 0; i < 10; i++) {          /* i++ 现在支持了 */
            gpio_write(13, i % 2);
            sleep_ms(200);
        }
        return 0;
    }

python tools\vxterm.py --sim        → 「上传到设备…」选 blink.c
                                     → 底部输入 RUN BLINK.C 回车
```

命令行同样行：

```powershell
python tools\vxcli.py --sim put blink.c
python tools\vxcli.py --sim cmd "RUN BLINK.C"
```

**不装任何软件，直接在设备上敲**（DOS 老手法，串口终端里）：

```
VX:\>COPY CON BLINK.C
extern int  gpio_mode(int pin, int mode);
extern int  gpio_write(int pin, int val);
extern void sleep_ms(int ms);
extern void con_write(char *s);
int main() {
    int i;
    gpio_mode(13, 1);
    con_write("blinking pin 13\n");
    for (i = 0; i < 10; i = i + 1) {
        gpio_write(13, i % 2);
        sleep_ms(200);
    }
    con_write("done\n");
    return 0;
}
.
VX:\>RUN BLINK.C
```

再想让开机自动运行，把 `BLINK.C` 打进 `VXAUTO.BAT`：

```
VX:\>COPY CON VXAUTO.BAT
START BLINK.C
.
```

## 14. 让屏幕和传感器说话：一个 20 行的温湿度表

接线：OLED 接 A4/A5（SDA 18 / SCL 19）+ 3.3V + GND；DHT22 数据脚接 **7 号**（VCC/GND 照接）。

```
VX:\>I2C                    ← 先确认屏幕在 0x3C 应答
VX:\>DHT                    ← 再确认传感器能读出数
VX:\>CC DEMO.C              ← 编译下面这段
VX:\>RUN DEMO.C             ← 屏幕上会显示两行读数
```

```c
/* DEMO.C - 读 DHT22，把结果画到 OLED 上（和 tests\demo_thermo.c 一字不差） */
int main() {
    int t, h, i;
    oled_clear();
    oled_text(0, "VX-OS THERMO");
    for (i = 0; i < 3; i = i + 1) {
        t = dht_temp(7);            /* 十分之一度，失败 -9999 */
        h = dht_hum(7);             /* 十分之一 %，失败 -1    */
        con_write("t="); con_writeint(t);
        con_write(" h="); con_writeint(h);
        con_writeln();
        if (t > 0) { oled_text(2, "DHT22 OK"); }
        if (t < 0) { oled_text(2, "DHT22 FAIL"); }
        oled_text(5, "PIN 7  A4/A5 I2C");
        sleep_ms(200);
    }
    return 0;
}
```

这段示例本身用 `_tmp\cctest.exe tests\demo_thermo.c`（只编译不跑，它有 `sleep`）
验证过能编过：`compiled: 1160 bytes`。板子上 `RUN DEMO.C` 时屏幕第 0 行是标题、
第 2 行是 `DHT22 OK`、第 5 行是用脚说明，串口打 `t=206 h=312` 这样的读数。

为什么这样写就能跑：`dht_temp` / `dht_hum` / `oled_text` 都是**本地库函数**，
VM 任务通过 `SYS` 指令调用它们，微秒级时序和 I2C 波形全部留在原子里；
任务本身仍然只能访问自己那 64 页虚拟地址空间，碰不到 GPIO/I2C 寄存器 ——
这就是「内存保护」和「外设能用」可以同时成立的原因。

### 14.1 实时温湿度面板 `LIVE.C`（一直刷新，串口同时打日志）

上面那段只读 3 次。要**持续实时显示**就用 `tests\demo_live.c`：每 2.1 秒采一次
（DHT22 自己的最小采样间隔），把温度、湿度各自写成一行 `T 20.2~C` / `H 30.9%`，
同时往串口打一行 `T=202 H=309`。脚本：

```
VX:\>PUT LIVE.C            ← 也可以用 vxcli: put demo_live.c LIVE.C
VX:\>START LIVE.C          ← 后台跑，命令行仍然可用
[pid 2] LIVE started in background
VX:\>PS
 PID  STATE    NAME       PC         STEPS
    2  sleep   LIVE       0x0000022E  17210
VX:\>KILL 2                ← 停掉
```

板子实测（`COM8`，VX-OS 0.9.8，24 秒抓了 12 个样本）：

```
T=202 H=309 | T=195 H=328 | T=195 H=328 | T=195 H=328 | T=195 H=327 ...
```

源码（`tests\demo_live.c`，**959 字节**，刚好卡在 1 KB 源码上限内）：

```c
/* live DHT22 panel: PUT LIVE.C, START LIVE.C, KILL <pid> to stop */
char g_row[24];
int g_p;
void pc(int c)
{
 if (g_p < 21) { g_row[g_p] = c; g_p = g_p + 1; }
 g_row[g_p] = 0;
}
void num(int v)
{
 int ip, i, d, st;
 if (v < 0) { pc('-'); v = -v; }
 ip = v / 10;
 st = 0;
 for (i = 100; i >= 1; i = i / 10) {
  d = (ip / i) % 10;
  if (d != 0 || st != 0 || i == 1) { pc('0' + d); st = 1; }
 }
 pc('.');
 pc('0' + v % 10);
}
int main()
{
 int t, h;
 oled_clear();
 oled_text(0, "VX-OS THERMO  LIVE");
 oled_text(1, "DHT22 PIN7  I2C 0x3C");
 while (1) {
  t = dht_temp(7);
  h = dht_hum(7);
  if (h >= 0) {
   g_p = 0;
   pc('T'); pc(' '); num(t); pc('~'); pc('C');
   oled_text(2, g_row);
   g_p = 0;
   pc('H'); pc(' '); num(h); pc('%');
   oled_text(3, g_row);
   con_write("T="); con_writeint(t);
   con_write(" H="); con_writeint(h);
   con_writeln();
  } else {
   oled_text(2, "SENSOR ERROR");
   oled_text(3, "CHECK PIN 7");
  }
  sleep_ms(2100);
 }
}
```

`~` 是一个字符的温度符号（字库里 0x5F 位置画的是度数圈），所以 `20.2~C` 显示成 `20.2°C`。
`num()` 干的事就是把「十分之一单位」的整数变成 `20.2` 这样的文本 —— 这个 C 子集没有
浮点也没有 `sprintf`。

**注意它会占满帧**：这个映像 2656 字节 = 3 页代码 + 1 页常量 + 1 页数据 + 1 页栈 =
板子上全部 6 帧。所以它跑着的时候再 `RUN` 别的程序会得到

```
VX:\>RUN HELLO.C
error: out of memory frames
  every frame is mapped - KILL a task (PS), or reserve swap space with SWAP <pages> and try again
```

要么 `KILL 2`，要么先 `SWAP 3` 让内核把面板任务的页换到磁盘上腾帧
（`SWAP` 一条命令可看 `pushed out / pulled back` 计数，实机跑换页本身也是通的）。

**不开板子也能验版式**：`python tools\probe_live_sim.py` 在模拟器里上传同一份
`LIVE.C`，用 `VX_OLEDDUMP` 把假 SSD1306 的显存导成 128×64 点阵图，并断言
「第 0/2/3 行有墨、其余行为空、宽 128」——字样和位置在没有屏幕的机器上就查得出来
（模拟器的假 DHT22 固定回 `20.0 C / 30.0 %RH`，导出图中第 2、3 行正是 `T 20.0~C` / `H 30.0%`）。

实机读数提醒：湿度这次读到 `92.5 %RH` 后一路降到 `74.4 %RH`（温度稳定在 21.2~22.1 °C）。
校验和每次都通过，读数是从高往低连续变化，说明是传感器被手碰过 / 刚上电还没干 ——
不是驱动算错（同一时刻 shell 的 `DHT 7` 和 VM 任务的数字一致）。

## 14.2 时钟面板 `CLOCK.C`（把 SD2405 的时间每秒刷到屏幕上）

源码在 `tests\demo_clock.c`（666 字节，编译器上限是 1023 字节），
整段只有一次 `rtc_now()` 调用是「硬件」，其余都是普通 C：

```c
char t[24];

void main()
{
    int rc, i;
    oled_clear();
    oled_text(0, "VX-OS CLOCK");
    rc = rtc_now(t);
    if (rc == 0) {
        oled_text(1, "SD2405 0x32 OK");
        oled_text(3, t);
        con_write(t);
        con_writeln();
    } else {
        oled_text(1, "NO CLOCK");
        con_write("rtc_now rc=");
        con_writeint(rc);
        con_writeln();
    }
    for (i = 0; i < 5; i++) {
        sleep_ms(1000);
        rc = rtc_now(t);
        if (rc == 0) oled_text(3, t);
    }
    oled_text(5, "done");
    con_write("clock demo done");
    con_writeln();
}
```

板上实测（`python tools\vxcli.py --port COM8 put tests\demo_clock.c CLOCK.C`）：

```
VX:\>CC CLOCK.C
compiled: CLOCK.VX  1244 bytes
VX:\>RUN CLOCK.C
[pid 2] CLOCK started
2026-12-27 00:30:21
clock demo done
[pid 2 CLOCK] finished
```

每秒刷一次 OLED 第 3 行，五秒后结束 —— 走时、显示、退出都齐了。

## 14.3 常驻面板 `PANEL.C`（时间 + 温湿度一直挂在屏幕上）

`tests\demo_panel.c`（804 字节）把两块硬件合到一块屏上，用**后台任务**跑，所以串口还能继续用：

```
row 0   VX-OS PANEL
row 1   2026-12-27 00:44:33        <- rtc_now()，每秒重读
row 2   T 20.6~C                   <- dht_temp(7)
row 3   H 31.5%                    <- dht_hum(7)
```

`~` 会渲染成度数符号（字体里 `0x5F` 那个字形），负数、`x.x` 一位小数由 `pc()/num()` 两个小函数拼出来。

```powershell
python tools\vxcli.py --port COM8 settime                 # 先把电脑时间写进 RTC
python tools\vxcli.py --port COM8 put tests\demo_panel.c PANEL.C
python tools\vxcli.py --port COM8 cmd "CC PANEL.C"        # compiled: PANEL.VX  2800 bytes
python tools\vxcli.py --port COM8 cmd "START PANEL.C"     # 后台跑，串口继续可用
```

板上实测（`START` 之后串口每秒一行日志，`PS` 里它在 sleep 等下一次采样）：

```
VX:\>START PANEL.C
[pid 2] PANEL started in background
T=206 H=315
T=206 H=314
VX:\>PS
 PID  STATE    NAME       PC         STEPS
    2  sleep   PANEL      0x0000024D  21911
VX:\>RTC
RTC SD2405AL at 0x32: 2026-12-27 00:44:33  Sun     <- 与 PC 同一秒
```

注意事项（都是真踩到的）：

- **它要吃掉全部 6 个物理页**（`MEM` 里 `6 free` → `0 free`），所以想再跑第二个任务得先
  `KILL 2`，或者 `SWAP 3` 腾地方；这也是为什么它是 `START` 而不是 `RUN`（`RUN` 在前台，
  会一直占着 shell 直到它退出，而这个程序是死循环）。
- **磁盘也要够**：`CC` 出来的镜像 2800 字节，第一次就是卡在
  `error: cannot write image (disk full?)` —— 那时盘上 6 个旧 demo（IO/DEMO/LIVE/CLOCK）占满了，
  `DEL` 掉几个就有了。
- **PC 模拟器能先验版式**：`VX_OLEDDUMP` 环境变量会把 128x64 的画面打成 ASCII 图，
  模拟器里跑同一个 `PANEL.C` 就能看到 `VX-OS PANEL / 2026-12-25 12:00:0x / T 20.0~C / H 30.0%`
  四行都排在正确的位置上（模拟器的假 RTC 与假 DHT 是固定值，所以只验版式不验数值）。
- 屏幕刷新是「整页重画 + 只写变化过的那一页」，`sleep_ms(1000)` 一次，肉眼看不到闪烁。

## 14.4 晶振 vs 单片机自己的钟：`DRIFT.C`（把漂移量一直显示出来）

用户想看「晶振（SD2405 里的 32.768kHz 晶体）到底准不准」。板上其实有两个时钟源：

| 时钟 | 来源 | 怎么读 |
| --- | --- | --- |
| 晶振 | SD2405AL 的晶体，掉电走 | `rtc_now(t)` → `2026-12-27 01:18:22` |
| 单片机自己的钟 | RA4M1 内部 HOCO 48MHz → SysTick → `millis()` | `time_ms()` |

`tests\demo_drift.c`（911 字节，编出 4032 字节映像）把**同一时刻的两种时间**并排画在屏上，
第三行就是两者的差：

```
row 0   RTC
row 1   2026-12-27 01:18:22       <- rtc_now()，晶体时间（含日期）
row 2   MCU 01:18:22              <- 开机时的晶体时间 + time_ms() 走过的毫秒
row 3   d+0.3s                    <- MCU 比晶体快多少（负数表示 MCU 慢）
row 4   T20.6~C H31.5%            <- DHT22 仍然在测
```

算法就三行：开机时把晶体时间记成 `c0`（秒）、`time_ms()` 记成 `m0`；之后每次

```
ms  = time_ms() - m0                 // 单片机的钟走过多少毫秒
now = sod(rtc_now())                 // 晶体说现在是一天中的第几秒
d   = ms - (now - c0)*1000           // 差值 = 漂移，毫秒
```

`d` 是毫秒，显示时除以 100 变成 0.1 秒单位交给 `num()`，于是屏幕上就是 `d+0.3s` 这种。

```powershell
python tools\vxcli.py --port COM8 settime                # 先把电脑时间写进 RTC
python tools\vxcli.py --port COM8 put tests\demo_drift.c DRIFT.C
python tools\vxcli.py --port COM8 cmd "CC DRIFT.C"       # compiled: DRIFT.VX  4032 bytes
python tools\vxcli.py --port COM8 cmd "START DRIFT.C"
```

想让开机自动挂上，把它写进 `VXAUTO.BAT`（`tools\hw_autoexec_cmds.txt` 就是干这个的）：

```
VX:\>TYPE VXAUTO.BAT
START DRIFT.C
```

板上实测（`VX-OS 0.9.10`，`REBOOT` 之后自动挂起来）：

```
VX:\>PS
 PID  STATE    NAME       PC         STEPS
    2  sleep   DRIFT      0x000003A1  30503
VX:\>MEM
physical: 6 x 1KB frames, 0 free
tasks: 1 / 4  mapped pages: 6
VX:\>RTC
RTC SD2405AL at 0x32: 2026-12-27 01:18:12  Sun
```

拿外部 samp 量了一次漂移（`tools\hw_drift_cmds.txt` = `RTC` + `MEM`，间隔 120 秒）：

```
01:18:22  uptime 23s
01:20:22  uptime 143s      <- 晶体 +120s，millis 也 +120s
```

也就是说这块板子两分钟里漂移小于 1 秒 —— 屏幕第三行会一直在 `d+0.4s` / `d-0.3s` 附近晃，
要看它慢慢跑偏得挂几十分钟（HOCO 标称 ±1%，一小时最多几十秒）。

要注意的：

- **它要 6 帧**（4 页代码 + 0 页只读 + 1 页数据 + 1 页栈）——正好把物理帧用光，
  所以别再 `START` 第二个程序。为什么是 4 页代码而不是 3：这个程序的**字符串常量为 0**
  （标题 `RTC` 是 `pc()` 逐字符画的，见 12 节那条），省下的那一页给了代码。
- **跨午夜会算错**：`sod()` 只取「一天中的秒数」，`now - c0` 在零点会变成负数。
  挂一天以上请按 `KILL 2` → `START DRIFT.C` 重来。
- `RTC SET` 之后 `c0` 不会自动跟着变（程序只在启动时读一次），要重开任务。
- 模拟器里验版式：`VX_OLEDDUMP` 打出来是
  `RTC / 2026-12-25 12:00:0x / MCU 12:00:0x / d+0.0s / T20.0~C H30.0%`
  （模拟器里两个钟同源，所以漂移恒为 0 —— 版式对、数值无意义）。
