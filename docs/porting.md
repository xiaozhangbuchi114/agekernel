# AGE 移植教程：适配新设备

本文说明如何把 AGE 移植到另一台 Android 设备。目标读者是能拿到该设备的 `boot.img`、能 `fastboot boot` 临时启动、并接受「每次验证都要重启」的开发者。

移植的本质是回答三个问题：

1. **内核加载在哪里、有多大** —— 决定 AGE 的保留区放在哪；
2. **这段内存在 DTB 里是空闲的吗** —— 决定要不要和厂商保留区抢地盘；
3. **内核入口长什么样** —— 决定钩子怎么打、怎么还原。

---

## 0. 准备

```bash
git clone <repo> && cd android-bootloader-dump
export PATH=$ANDROID_NDK/toolchains/llvm/prebuilt/*/bin:$PATH   # 需要 clang / ld.lld / llvm-objcopy
cd /path/to/age && make help 2>/dev/null || true
```

需要准备：

- 目标设备的 **boot 分区镜像**（`boot_a.img`，同一 build 最好）；
- 目标设备的 **真实 DTB**（可从运行中的设备取：`su -c "cp /sys/firmware/fdt /data/local/tmp/ && cat"`）；
- 设备内核源码版本信息（`uname -r`），LKM 需要匹配 vermagic；
- 一份能跑的 stock `boot.img` 用于对照。

> 所有验证都只用 `fastboot boot <img>`（内存加载），**不要 `fastboot flash`**。boot 分区保持原样，失败重启即恢复。

---

## 1. 建立平台目录

```
platforms/
  plr110.mk      ← 已有；复制一份改成你的设备
```

新平台至少定义下面这些宏（照 `plr110.mk` 逐项改）：

| 宏 | 含义 | 怎么确定 |
|---|---|---|
| `KERNEL_BASE_ADDR` | 内核被加载到的物理地址 | `boot.img` 里内核入口/装载地址，或 `/proc/iomem` 中 Kernel code 段 |
| `KERNEL_REGION_SIZE` | 内核区大小 | 一般 64 MiB，按设备实际占用取整 |
| `AGE_LOAD_ADDR` | AGE 固件链接基址 | 内核区之后、2 MiB 对齐、不与厂商保留区冲突 |
| `AGE_STAGE_SIZE` | AGE 窗口大小 | ≥ 镜像 + 池 + arena，2 MiB 对齐 |
| `AGE_MODULE_HEAP_ADDR` / `AGE_MODULE_HEAP_SIZE` | XOX 模块堆 | 独立 2 MiB 对齐窗口，建议 448 MiB |
| `AGE_PHYS_WINDOW_ADDR` / `AGE_PHYS_WINDOW_SIZE` | 物理访问窗口 | 4 KiB，选一段不会被内核使用的高位 VA |
| `AGE_LINEAR_PHYS_BASE` / `AGE_LINEAR_PHYS_SIZE` | 线性预映射范围 | 从设备 RAM 起点到 RAM 最高地址（见第 3 步） |

**重要**：`include/age_config.h` 里的默认值只做兜底，且与多数厂商保留区冲突。平台 mk 必须显式传入这些宏，不能依赖默认值。

---

## 2. 看清内核镜像结构

现代高通设备的内核通常是**带 EFI stub 的 ARM64 Image**：

- offset 0 是 `MZ`（DOS 头），不是 `b` 指令；
- offset 0x38 是 `ARM\x64` magic，offset 0x40 是 `PE\0\0`；
- 真正入口在 PE `AddressOfEntryPoint`。

检查命令：

```bash
python3 - <<'PY'
import struct
data = open('boot_a.img','rb').read()
# 解析 Android boot image v4 头，取出 kernel
PY
xxd -l 0x50 boot_a.img
```

这决定了钩子位置：AGE 的钩子写在 **offset 4**（`code1` 字段），保留 offset 0 的 `MZ` 不变，否则 AVB / 引导器校验会失败。

---

## 3. 摸清物理内存布局

在目标设备上（已 root）取真实区间：

```bash
su -c "cat /proc/iomem" | grep -i 'system ram'
su -c "grep MemTotal /proc/meminfo"
```

要点：

- RAM 往往**不连续**：低端一小段 + 高位一大段是常见形态（例如 plr110 是 `0x80000000` 起一小段，主体在 `0x8c0000000`，最高 `0xaffdbf000`）。
- 厂商保留区（Gunyah / TZ / dsm / xbl）通常占满低端，AGE 不能落进去。
- `AGE_LINEAR_PHYS_SIZE` 要覆盖到 RAM 最高地址，否则 `phys_read/write` 会因范围检查返回 `AGE_EINVAL`。

用真实 DTB 校验布局：

```bash
make PLATFORM=<dev> layout-check RUNTIME_DTB=/tmp/fdt.bin
```

脚本会检查：AGE 与模块堆都在内核区内、互不重叠、不被厂商保留区覆盖。

### 自动扫描推荐布局

新设备不要直接猜地址。把设备的 runtime DTB 取回来后，可以用扫描脚本从
RAM 中扣除 reserved、initrd 和内核窗口，自动挑选 2 MiB 对齐、位于内核区内
的 AGE stage，并在独立的 1 GiB L1 slot 中挑选模块堆：

```bash
python3 scripts/plan_memory_layout.py \
  --runtime-dtb /tmp/fdt.bin \
  --kernel-start 0x<内核加载基址> \
  --kernel-size 0x<Kernel region 大小> \
  --age-size 0x03E00000 \
  --heap-size 0x0C800000
```

脚本会直接输出可写入 `platforms/<dev>.mk` 的布局字段，并用
`validate_runtime_layout` 复核结果。已知内核镜像大小时可传
`--kernel-image-size`；`--kernel-window` 指定最小内核窗口。若扫描不到满足
约束的空闲块，脚本会失败并提示，而不是生成会与保留区或页表槽位冲突的布局。

---

## 4. DTB 保留区与交接

AGE 在启动时把自身与模块堆从 DTB 的可用内存里摘出去（`age_fdt_copy_add_memreserve`）。这一步不能省，否则 Linux 会把这段内存分配出去。

- 保留区信息会体现在运行期 `/proc/iomem` 的 `reserved` 条目里；
- `MemTotal` 会相应减少（模块堆越大减得越多）。256 MB 级别的堆在 12 GB 设备上不易察觉，但不要离谱地占满。

---

## 5. 钩子与还原

`outer_main.c` 负责：

1. 在内核入口处打钩子（`KERNEL_BASE_ADDR + 4`），跳到 AGE；
2. 重定位 DTB 并加 memreserve；
3. 交给 resident 后，**把入口处的钩子就地还原**再跳回 Linux。

移植时：

- 记下原指令，还原时必须写回原样；
- 不要动 offset 0（`MZ`）；
- 不要删掉 DTB 重定位与 memreserve 这两段逻辑。

---

## 6. 构建与首次启动

```bash
make PLATFORM=<dev> AGE_FAILOVER=1 -j8 all
make PLATFORM=<dev> AGE_FAILOVER=1 verify
make PLATFORM=<dev> AGE_FAILOVER=1 unsigned-boot \
     BOOT_TEMPLATE=/path/to/stock_boot.img \
     BOOT_OUTPUT=dist/<dev>/boot_age_failover.img
```

产物为可用 `fastboot boot` 的 boot 镜像（已剥 AVB footer / signature）。

```bash
adb reboot bootloader
fastboot boot dist/<dev>/boot_age_failover.img
```

判断是否接管成功：

```bash
adb shell su -c 'ls -l /dev/age*'          # 节点存在即 AGE 起来了
adb shell su -c 'dmesg | grep -i arrog'    # 或看 AGE 日志
```

失败时设备会自行重启回 `boot_a`；如果卡在 fastboot 界面，长按电源 + 音量上强制复位。

---

## 7. 控制通道：LKM 与 SA（Standalone）

AGE 支持两种控制通道，二者可以同时使用：

- **LKM**：加载 `age_ring_map.ko`，由它把 AGE 的 IPC 物理窗口映射给 root 进程。
- **SA（Standalone）**：不加载任何内核模块，用户态进程映射匿名 mailbox 页，由 AGE 通过任务遍历和页表转换直接访问。该通道需要内嵌匹配内核的 `kernel_profile` 和可选 KASLR `KERNEL_ANCHORS`。

`age_bridge` 通过环境变量 `AGE_MODE` 或命令行 `--mode` 选择模式：

```bash
AGE_MODE=lkm  /data/local/tmp/age_bridge status   # 只走 LKM
AGE_MODE=sa   /data/local/tmp/age_bridge status   # 只走 SA（Standalone）
AGE_MODE=auto /data/local/tmp/age_bridge status   # 默认：优先 SA，SA 不可用时用 LKM
/data/local/tmp/age_bridge --mode sa status
```

`status` 输出会带 `mode=SA` 或 `mode=LKM`。APK 不再提供手动模式选择：连接时优先尝试 SA，SA 不可用时才自动加载并切换到对应内核版本的 LKM（5系/6系模块内置于 APK）；首页在「AGE 运行中」右侧显示当前实际模式。

LKM 模式下，`host/linux-6.12/ringmap/age_ring_map.c` 只做一件事：让 root 进程 mmap AGE 的 IPC 窗口。移植要点：

| 项 | 取值 |
|---|---|
| 物理地址 | 与平台 mk 的 `AGE_IPC_ADDR` 一致（plr110 为 `0xAF000000`） |
| 大小 | 与 `AGE_IPC_SIZE` 一致（12 MiB） |
| 设备号 | 独立 chrdev，目前固定 **major 233 / minor 0**；换设备前先 `cat /proc/devices` 确认 233 空闲 |
| vermagic | 必须与目标内核完全一致，否则 `init_module` 报 `-EINVAL` |

构建（DDK 容器或等价的交叉工具链）：

```bash
make -C host/linux-6.12/ringmap
# 产物 age_ring_map.ko
```

若 vermagic 不一致，需要改写 `.modinfo` 里的 `vermagic=` 字段（把整个 `.modinfo` 移到文件末尾并更新 section header 偏移/大小，避免破坏 ELF 布局）。

加载与验证：

```bash
adb push age_ring_map.ko /data/local/tmp/
adb shell su -c 'insmod /data/local/tmp/age_ring_map.ko'   # 或用 init_module 小工具
adb shell su -c 'ls -l /proc/modules | grep age'           # 隐藏后应为空
adb shell su -c 'cat /proc/devices | grep 233'             # 233 上应有名字
```

模块在 `init` 末尾会做自我隐藏：摘出模块链表与 `/sys/module`，所以 `/proc/modules`、`/proc/kallsyms`、`/sys/module` 都查不到它；代价是**不能 rmmod**，改代码后要重启。

### SA（Standalone）模式

`age_direct_mailbox` 实现 SA 模式：

- 用户态 `age_bridge` 在 `AGE_DIRECT_MAILBOX_VA` 映射一个匿名页，并把进程名设为 `age_direct`。
- AGE 使用内嵌的 kernel profile 遍历 `init_task` 找到该进程，取其 `mm->pgd`，通过目标进程页表把 mailbox 的虚拟地址转换成物理页，再直接读写 mailbox 和请求/响应缓冲区。
- SA 和 LKM 两种模式都保留；`auto` 下优先 SA，SA 不可用时才使用 LKM。

SA 通道要求把对应内核的 256 字节 profile 内嵌进固件：

```bash
python3 scripts/make_kernel_profile.py --vmlinux /path/to/vmlinux \
    --btf-json /path/to/vmlinux.btf.json \
    --physical-end 0x100000000 \
    --kernel-root-pa 0x... --page-offset 0x... \
    --kernel-phys-base 0xA8000000 \
    --anchors-output /tmp/age-anchors.bin \
    --output /tmp/age-profile.bin

make PLATFORM=plr110 \
    KERNEL_PROFILE=/tmp/age-profile.bin \
    KERNEL_ANCHORS=/tmp/age-anchors.bin \
    inner_shell.bin
```

profile 必须与启动内核完全匹配；未提供 `KERNEL_PROFILE` 时SA 通道保持关闭，仍走 LKM 路径。

### KASLR 运行时重定位

如果内核启用了 KASLR，静态 profile 中的 `init_task_va`、`kimage_voffset`、`page_offset` 等地址会在启动后失效。打开 `--anchors-output` 会生成一个 128 字节的 anchor 描述（同时内嵌在固件中）：

- `kimage_voffset` 符号位置：resident 读取运行时 `kimage_voffset` 变量，恢复内核镜像虚拟地址随机偏移；
- `memstart_addr` 符号位置：存在时读取运行时线性映射偏移，重定位 `page_offset`；
- `text_link_va` 与 `kernel_phys_base`：用于计算 kernel image 的物理位置；可选 `--kernel-phys-scan-start/end` 在预期基址失败时按 2 MiB 对齐扫描。

resident 不会直接使用静态 profile：它先在物理内存中验证锚点，重定位一份 profile 副本，并通过 `init_task` 任务链表探测校验后才启用SA 通道。任一校验失败都会保持 profile 未安装状态并继续回退 LKM，避免用错误地址访问内核内存。未内嵌 anchor 时保持旧的静态 profile 行为。

---

## 8. 用户态与控制端

- `host/age-ring/age_bridge.c`：把 `AGE_RING_MAJOR/MINOR`、`AGE_RING_NODE` 改成新平台的取值；`AGE_IPC_WINDOW` 的物理地址与大小也要对齐。
- `host/age-apk/`：改 `AndroidManifest.xml` 的包名与 `age_bridge` 资源即可；`build.sh` 会重新打包 bridge 并签名。
- 若设备不再使用 KernelSU，需要把 `su -c` 换成你自己的提权通道。

---

## 9. 验证清单

移植完成的判定标准（按顺序做一遍）：

| # | 检查 | 期望 |
|---|---|---|
| 1 | `fastboot boot` 后系统正常进 Android | 是 |
| 2 | `age_bridge info` 返回 `runtime=2`（READY） | 是 |
| 3 | `age_bridge ping` 返回 `status=0` | 是 |
| 4 | `age_bridge load x.xox` 返回 `load status=0 id=N` | 是 |
| 5 | `age_bridge list` 看到模块且 `state=2`（运行中） | 是 |
| 6 | 等待 ≥5 s 后模块仍 `state=2`，`module_timeouts=0` | 看门狗契约成立 |
| 7 | `age_bridge services` 能看到模块发布的 API | 服务链路通 |
| 8 | `age_bridge peek <pid> <so基址> 64` 读到 ELF 头 `7f 45 4c 46` | VA→PA→物理读通 |
| 9 | `/dev` 下无 `ageipc`、`/proc/modules` 无模块 | 隐藏生效 |
| 10 | 断电重启回到 stock 系统 | boot 分区未被改动 |

---

## 10. 常见失败与定位

| 现象 | 大概率原因 | 处理 |
|---|---|---|
| 启动后黑屏/无 adb | AGE 钩子写错或还原失败 | 检查 offset 4 的原指令与还原路径；用 trace 区（`AGE_BOOT_TRACE_ADDR`）定位阶段 |
| `init_module: EINVAL` | vermagic 不一致 / 符号缺失 | 重编 LKM 或按第 7 节改写 `.modinfo` |
| `info status=-12`（ETIMEOUT） | resident 未响应（可能死循环或页表装错） | 查看 boot trace 最后一条 stage；确认线性映射的 L1 槽位没越界 |
| `load status=-15` | 镜像解析失败 | 用 `scripts/xox4_tool.py verify` 在本机复现，逐项核对头字段 |
| `load status=-4` | 同身份模块已在运行 | 先 `unload` |
| `load status=-1` | 模块内 API 返回 EINVAL（常见：物理地址越界、缺 capability） | 检查 manifest 的 capabilities 与地址范围 |
| 模块几秒后变 `state=4` | 没在超时内 heartbeat | 在 `TICK` 里调用 `runtime->heartbeat` |
| `peek` 返回 `unmapped va=` | 目标页未驻留 | 让目标先访问该页，或改读已驻留区域 |

---

## 11. 多设备共存

建议的目录约定：

```
platforms/
  plr110.mk
  <newdev>.mk
dist/
  plr110/boot_age_failover.img
  <newdev>/boot_age_failover.img
```

后续做 kernel profile 时，把每个设备的 `.bin` 放到 `platforms/<dev>/kernel_profile.bin`，里面带 build id；固件在启动时比对 build id，不匹配就跳过需要 profile 的功能（`task_open`、`process_root` 等），而不是整体失败。

---

## 12. 注意事项

- 每次改动地址后**必须**同步 `platforms/<dev>.mk` 的四个宏（`AGE_LOAD_ADDR`、`AGE_STAGE_SIZE`、`AGE_MODULE_HEAP_ADDR`、`AGE_MODULE_HEAP_SIZE`），否则会出现布局重叠或加载到保留区。
- 改布局后跑 `layout-check`，并确认校验用的是**真实 DTB**（不是加密的 ABL）。
- 不要依赖 `age_config.h` 的默认地址；那些值只适用于旧布局。
- 保留区缩小后记得同步 `AGE_IPC_ADDR` 与 LKM 里的物理地址。
