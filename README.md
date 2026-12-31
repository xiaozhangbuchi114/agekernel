# AGE — Arrogance

AGE 是一个运行在独立 CPU 上的 EL1 执行环境，在 Android 内核启动前完成接管，之后与 Linux 并行运行。它自己管理页表、异常向量、定时器和内存池，对外提供三样东西：

- **不经过 Linux 的内存访问**：按物理地址读写、按目标进程虚拟地址读、跟随指针链；
- **可加载模块（XOX）**：签名可选，模块以 `.xox` 镜像分发，装载后由 AGE 周期性驱动；
- **控制平面**：一个共享内存窗口 + 少量操作码，root 进程据此查询状态、装载模块、读写内存。

```
        boot.img (AGE 固件)
              │  fastboot boot（不动分区）
              ▼
     ABL ──► AGE 外层壳（内核区，打钩子）
              │
              ├─► 重定位 DTB + memreserve（把 AGE/模块堆从 Linux 可用内存里摘出）
              ├─► resident 起在独立 CPU（自带页表/GIC/定时器）
              └─► 就地还原内核入口钩子 ──► Linux 正常启动
                        │
                        ├── IPC 窗口（12 MiB @ 0xAF000000）
                        └── XOX 模块堆（448 MiB）
```

---

## 目录结构

| 路径 | 内容 |
|---|---|
| `age_main.c` / `outer_main.c` | 内外两层入口：接管、DTB 处理、钩子还原 |
| `resident/` | 常驻体：页表、异常、IPC、调度、物理内存、模块执行器 |
| `core/` | 与平台无关的内核：模块注册表、服务总线、补丁、异步、故障处理 |
| `xox/` | 镜像解析与链接（格式校验、重定位） |
| `include/age/` | 所有对外 ABI 头文件 |
| `examples/xox/` | 可直接构建的模块示例（minimal / memtest / diagnostic） |
| `host/age-ring/` | 用户态参考实现：`age_bridge`、`age_load`、`mem_bench` |
| `host/linux-6.12/ringmap/` | 极简 LKM：只负责把 IPC 窗口映射给 root 进程 |
| `host/age-apk/` | 无 Gradle 的控制端 APK（三页 UI + adb 广播接口） |
| `platforms/` | 每个设备一份 `.mk`（地址、尺寸） |
| `scripts/` | 打包、校验、布局分析、镜像生成 |
| `docs/` | [开发者 API](docs/xox-api.md)、[移植教程](docs/porting.md) |

---

## 快速开始

### 1. 构建固件

```bash
export PATH=$ANDROID_NDK/toolchains/llvm/prebuilt/*/bin:$PATH
make PLATFORM=plr110 AGE_FAILOVER=1 -j8 all
make PLATFORM=plr110 AGE_FAILOVER=1 verify
make PLATFORM=plr110 AGE_FAILOVER=1 unsigned-boot \
     BOOT_TEMPLATE=dist/plr110/boot_a_stock.img \
     BOOT_OUTPUT=dist/plr110/boot_a_age_failover.img
```

`AGE_FAILOVER=1` 让交接失败时能降级进 Linux，调试阶段建议开启。

### 2. 临时启动

```bash
adb reboot bootloader
fastboot boot dist/plr110/boot_a_age_failover.img
```

**只做 `fastboot boot`**：不写分区，重启即回到原系统。准备好长按「音量上 + 电源」强制复位。

### 3. 映射 IPC 窗口并验证

```bash
make -C host/linux-6.12/ringmap                     # 产出 age_ring_map.ko
adb push age_ring_map.ko /data/local/tmp/
adb shell su -c 'insmod /data/local/tmp/age_ring_map.ko'
adb shell su -c '/data/local/tmp/age_bridge info'   # 期望 runtime=2
```

### 4. 跑一个模块

```bash
cd examples/xox/minimal && make          # 未签名模块，可直接分发
adb push module.xox /data/local/tmp/
adb shell su -c '/data/local/tmp/age_bridge load /data/local/tmp/module.xox'
adb shell su -c '/data/local/tmp/age_bridge list'
```

> 签名是可选的。历史上需要 Ed25519 密钥签发，分发成本太高；现在 `signature_size = 0` 的镜像会直接加载。带签名的镜像仍会在固件声明具备验签能力时被校验。

---

## 模块模型

XOX 模块是一个位置无关的 ARM64 镜像，入口固定：

```c
age_status_t age_xox_entry(const struct age_xox_runtime *runtime,
                           age_module_id_t module_id,
                           uint32_t event,
                           const void *payload,
                           size_t payload_size);
```

生命周期事件：`PROBE → INIT → START → (TICK 周期) → QUIESCE → STOP → FINI`。

`TICK` 每 100 ms 投递一次，是模块在 `START` 返回后唯一能进代码的通道，因此**续期看门狗必须在 `TICK` 里做**：

```c
if (event == AGE_XOX_START || event == AGE_XOX_TICK)
    return runtime->heartbeat(runtime->context, module_id);
```

忘了 heartbeat 的后果是模块被隔离（`state=4`），不会拖垮整机。

模块可用 35 个运行时调用，覆盖内存、物理读写、任务/内存枚举、服务发布与调用、异步、事件、线程、补丁。详见 [docs/xox-api.md](docs/xox-api.md)。

---

## 提交 XOX 模块

开源模块列表由独立的 Gitee 仓库 [su-qiufeng/age-xox](https://gitee.com/su-qiufeng/age-xox) 维护；APK 的「模块 → 开源模块」会读取其中的 `modules.json`。提交一个新模块不需要修改 AGE 核心：

1. 按 [docs/xox-api.md](docs/xox-api.md) 实现模块，并参考 `examples/xox/minimal` 构建 `.xox` 镜像。
2. 校验镜像并计算元数据：

```bash
python3 scripts/xox4_tool.py verify module.xox
wc -c < module.xox
sha256sum module.xox
```

3. 在 `su-qiufeng/age-xox` 仓库中添加文件：

```text
modules/<id>.xox
```

4. 在 `modules.json` 的 `modules` 数组中追加条目，例如：

```json
{
  "id": "example",
  "name": "example.demo",
  "title": "Example Demo",
  "description": "Short description of the module.",
  "version": "1.0.0",
  "file": "example.xox",
  "size": 12345,
  "sha256": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
  "url": "https://gitee.com/su-qiufeng/age-xox/releases/download/v1.0.0/example.xox"
}
```

其中 `name` 是模块 manifest 的模块名，`size` 和 `sha256` 必须与实际 `.xox` 文件一致，APK 下载后会校验这两项。

5. 在 `age-xox` 仓库创建 Release 并直接上传 `.xox` 文件（不要打包成 zip），使 `url` 指向该 Release 附件；同时在 `modules/` 目录保留同名文件，作为 Gitee Contents API 的下载回退。
6. 向 `su-qiufeng/age-xox` 提交 Pull Request；合并后 APK 刷新开源模块列表即可看到新模块。

---

## 控制平面

控制窗口 12 MiB：

```
0xAF000000  control_data (8 MiB) + mailbox + control_ring (32 × 4 KiB)
0xAFBFF000  boot trace (4 KiB)
```

小请求走 ring（每槽 4 KiB），大块数据（模块镜像、物理读写）走 mailbox。

操作码：`PING`、`GET_INFO`、`XOX_LOAD`、`XOX_UNLOAD`、`MARK_STABLE`、`SERVICE_CALL`、`ASYNC_SERVICE_REGISTER/UNREGISTER`、`LOG_READ`、`XOX_UPDATE`、`XOX_LIST`、`SERVICE_LIST`、`PHYS_READ`、`PHYS_WRITE`。

参考实现 `host/age-ring/age_bridge.c` 的常用子命令：

```bash
age_bridge info|status|list|services
age_bridge load <path.xox> | unload <id>
age_bridge maps <pid> [filter] | base <pid> <name>
age_bridge peek <pid> <va> <len> | chain <pid> <va> <len> [off…]
age_bridge physpeek <pa> <len> | physbench <pa> <len> <iters>
```

---

## 内存访问

AGE 不需要经过 Linux 就能读写物理内存：resident 在启动时把 DRAM 一次性预映射进自己的地址空间（2 MiB block，plr110 覆盖 `0x80000000`–`0xC00000000`），运行期读取就是 `memcpy`，**不修改任何 PTE、不触发 TLB 失效**。

实测（微信 `.so`，单次 opcode）：

| 粒度 | 耗时 | 吞吐 |
|---|---|---|
| 4 KiB | ~3 µs | ~1.0 GiB/s |
| 64 KiB | ~40 µs | ~1.6 GiB/s |
| 1 MiB | ~750 µs | ~1.4 GiB/s |

`physical` 地址的换算由用户态通过 `/proc/<pid>/pagemap` 完成（`age_bridge peek`）；地址越界返回 `AGE_EINVAL`。写入等价可用，但地址窗口内存在 MMIO 空洞，写之前要确认目标属于 RAM。

---

## 隐藏面（OPSEC）

- **LKM 自隐藏**：`init` 末尾 `kobject_del(&THIS_MODULE->mkobj.kobj)` + `list_del_init(&THIS_MODULE->list)`，`/sys/module`、`/proc/modules`、`/proc/kallsyms` 均查不到；代价是不能 `rmmod`。
- **不建常驻设备节点**：模块注册独立 chrdev（plr110：major 233 / minor 0），bridge 每次 `mknod /dev/.agx` → `open` → `unlink`，`/dev` 与 `/proc/misc` 都不留条目。
- **运行期无 TLB 操作**：线性预映射在启动时一次建立，读路径不广播 TLB 失效。
- **仍未消除的痕迹**：AGE 保留区与模块堆在 `/proc/iomem` 中是无名 `reserved`，`MemTotal` 相应减少；VA→PA 目前依赖用户态读 `pagemap`（内核可见）。后者可以通过在 AGE 内部定位 `task_struct` 来消除。

---

## 构建开关

| 变量 | 默认 | 说明 |
|---|---|---|
| `PLATFORM` | `plr110` | 选择 `platforms/<name>.mk` |
| `AGE_FAILOVER` | `0` | `1`：交接失败时降级进 Linux |
| `AGE_STANDALONE` | `0` | `1`：不交接到 Linux，仅 resident 常驻（无 adb 可观测） |

---

## 文档

- [开发者 API 参考](docs/xox-api.md)：模块格式、生命周期、35 个运行时调用、IPC 操作码、状态码、桥接工具。
- [移植教程](docs/porting.md)：新设备的平台宏、内存布局分析、DTB 保留区、LKM vermagic、验证清单与故障定位。
- [v4 迁移说明](docs/v4-migration.md)：从旧命名（ghost）迁移到 AGE 的差异记录。

---

## 许可证

本项目以 **GNU General Public License v3.0** 发布，全文见 [LICENSE](LICENSE)。

```
AGE (Arrogance) — independent EL1 runtime for ARM64 Android devices
Copyright (C) 2026 the AGE contributors

This program is free software: you can redistribute it and/or modify it under
 the terms of the GNU General Public License as published by the Free Software
Foundation, either version 3 of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful, but WITHOUT ANY
WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A
PARTICULAR PURPOSE.  See the GNU General Public License for more details.
```

第三方代码保留各自原来的许可证（`third_party/monocypher` 为 CC0/BSD-2-Clause，
`rust/` 下的 crate 使用 GPL-3.0-or-later）。

---

## 免责声明

本项目直接操作内核加载流程与物理内存，仅用于你自己拥有的设备与授权环境。修改启动流程、写物理内存都可能造成设备无法启动或数据损坏；请始终使用临时 `fastboot boot`，并在动手前确认可以硬件复位。
