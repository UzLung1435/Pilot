# A7 C II (ILCE-7CM2 2.01) CP 补丁工作进度与关键发现

日期：2026-11-30
适用：`Pilot/patch/cp/a7c2_uipc_v4/`、三份 `patch.a7c2*.json`、CP 侧 uipc v4 写入通道

---

## 0. 一句话现状

给 A7 C II 的 CP 固件加一条 uipc v4 写通道（用于运行时写 CP RAM）。经过多轮静态验证、host 测试和一次真机失败后，当前方案是**形态 0：直接把原厂建表调用里的 XN 标志位翻转**（`file 0x4EC` 的 `0xD→0xF`），共 3 处补丁。此前的形态 1（开机 stub 额外映射两页）真机未生效、调用补丁时 CP panic，已废弃。相机当前装着形态 1，需要先还原成原厂再刷形态 0。

---

## 1. 目标与背景

Pilot 的 CP 读路径走 `/dev/pcidma`（`ioctl 0x40185001`），不需要 CP 补丁。但**写 CP 的 code 区**需要 CP 侧有能接收 uipc 帧并落地的处理函数，原厂固件没有，所以要在 CP 里插一段：

```
主机 pilot_cp_mem.c
  osal uipc route 0x90030001 → cmd 0x7E → cp_receiver_hook
                                           ├ 非 0x7E：原样放行
                                           ├ 0x00   ：原样放行
                                           └ 0x7E   ：cp_patch_apply(msg, length)
```

`cp_patch_apply` 做白名单校验（CODE/DATA 窗口）、DACR 绕过写、读回校验，并把结果写到状态页 `STATUS_VA 0x00C64180`（`'PTCH'` 魔数）。

---

## 2. 三个 CP 基线（FL23 状态）

| 文件 | SHA-256 前缀 | FL23 状态 |
|---|---|---|
| `backup2.4/cpapp-b.bin.bin` | `f5a47758…` | 原厂 CP，未打 FL23（32/32 窗口为 before） |
| `backup1.4/candidate/cpapp-b.bin` | `30a59552…` | 已打 FL23（31/32 为 after；`0x1100b80` 曲线段中段 528 B 有自定义 LUT） |
| `backup1/candidate/cpapp-b.bin` | `60a9de1a…` | FL23 preview 候选，旧 helper 字节 |

三个镜像大小均为 `0x1140B80`（18,090,880 B），四处补丁窗口字节完全相同，无需按机型重定位，只需按源 SHA 生成各自 spec。

---

## 3. 关键发现（按时间线）

### 3.1 补丁偏移与 VA 映射（已复核正确）

- **VA = 文件偏移 + `0x108000`**（头部入口 VA `0x619EA0` ↔ 文件 `0x511EA0` 双向验证）
- receiver hook：文件 `0x003ABB0A`（VA `0x004B3B0A`），原字节 `30 78 18 b1`，全镜像唯一
- handler cave：文件 `0x00B5BEA4`（VA `0x00C63EA4`），连续 8,320 B 全零
- 跳转：`b0 f3 cb b1` = `B.W +0x7B0396` → `0xC63EA4`

### 3.2 cave 落在 XN=1 段（核心障碍）

- 引导区 `file 0x768..0x970` 是短描述符页表构造函数，调用点 `file 0x4D0/4EC/500/518`
- A6700 的 cave `0xC12D68` 在 code_header 段（XN=0，可执行）
- A7 C II 的 cave `0xC63EA4` 落在 `readonly_data`（`0xC30000..0x10C6B84`），原厂用 `r3=0xD` 映射，L2 small-page 描述符 `0x63F`（bit0 XN=1，不可执行）
- **不解决 XN，第一次 `B.W` 进 cave 就取指异常**，与是否跨 4 KiB 页无关

页表描述符计算（引导区函数逐条解码）：

| r3 | L2 描述符 | XN(bit0) | 可执行 |
|---|---|---|---|
| `0xF` code_header | `0x63E` | 0 | 是 |
| `0xD` readonly_data | `0x63F` | 1 | 否 |
| `0xC` init/runtime | `0x41F` | 1 | 否 |

`0xD→0xF` 只翻转 XN（`0x63F→0x63E`），AP/缓存位不变。

### 3.3 形态 1：开机单页重映射（已废弃）

曾实现过"只放开 cave 两页"的方案：

- `boot-remap-hook` @ `0x4F4`：`ldr r2,[r4,#0x13c]` → `bl 0xC65E00`
- `boot-remap-stub` @ `0xB5DE00`：52 B ARM stub，调原建表函数 `0x108768` 把 `VA 0xC63000..0xC65000` 以 `r3=0xF` 重映射

静态核对全部正确：MMU 使能调用 `bl 0x108070` 在 `0x108728`，hook 在之前 `0x234` 字节；PA 基址 `0xB3B000` 正确；栈偏移 `[sp,#0x24]` 对应原 `[sp,#0xC]` 正确。**但真机实测该重映射未生效，调用 UIPC 补 RAM 时 CP panic（灰屏）**。结论：额外建表调用依赖 L2 表池分配、PA-base 选择值和不被后续覆盖，任一环节失真都不生效，静态验证不足以证明。

### 3.4 `osal_msg_size` 归属与定位（解决探测失败）

README 曾写"A7 C II 上没定位到 osal_msg_size，改用 `length=0` 单条目模式"。查明这是错的：

- **它是 CP 侧函数，不是 appFw 的函数**。appFw.a7c2.so 的 ELF 符号表里 `osal_msg_size` 是 `UND`（仅引用）
- A6700：`0x00BCFE2E`（link.ld 写 `0x00BCFE2F`，Thumb 标记位）
- **A7 C II：`0x00BEC28E`（文件 `0x00AE428E`）**，三份 CP 镜像都有，与 A6700 逐字节相同
- 函数体 18 B：`cbz r0,+6; ldr r0,[r0,#-8]; bx lr; movw r0,#0xfc00; movt r0,#0xffff; bx lr`

**探测帧 bug**：host 实测（`tmp/cp_handler_host_test.c`）表明，`length=0` 时 20 B `size=0` 探测帧读 `msg[12]=0`，handler 返回 `BAD_LENGTH(1)` 且**不写状态页**；主机 `wait_ack` 超时 → `g_cp_uipc_v4_state=-1` → 判定非 v4 → code 写通道不可用。而传真实 `length=20` 时返回 `BAD_WIDTH(7)` 并正确写状态页，v4 通道判定成功。

**调用方式陷阱**：link.ld 的绝对符号 `osal_msg_size=0xBEC28F` 被 GNU ld 当成 ARM 目标，生成 `blx 0xBEC28C`（切 ARM 状态 + 清 bit0）会导致 CP 崩溃。改用 `movw/movt r3,#0xBEC28F` + `blx r3`，靠 Thumb 标记位精确落在 `0xBEC28E`。

### 3.5 其他工程问题

- **CP writer 硬编码 A6700 长度**：`cpdelta.so` 里 `0x1112B8`（A6700）vs A7 C II `0x1140B80`，报 `bad_original_length`。已生成 `patch/cpdelta_a7c2.so`（改 2 条 AArch64 立即数指令），`cp_flash.py` 按机型自动选 writer
- **AP writer 头不匹配**：通用 `pilot_ap_flash.so` 回 `A6700PILOTFLASH`，A7C II map 期望 `A7C2PILOTFLASH`。已建 `patch/build_pilot_ap_flash_a7c2.sh`
- **DSO 文件名**：用户要求统一用 `/usr/lib/pilot.so`（不用 `pilot_a7c2.so`）。已改 island slot `0x400`、map runtime 字段，身份隔离靠导出符号 `pilot_a7c2_v1_marker`
- **认证后重启**：`round 1` 后 `auth.stop()`（StopSenser）会让 A7 C II 重启。加了 `PILOT_SKIP_AUTH_STOP=1` 诊断开关跳过它
- **island payload 长度 bug**：改文件名时 slice 用错长度，1280 B → 1285 B，报 `invalid patch window`。已修（`work/repair_island_payload.py`）
- **`libJit.so` 可删**：它是一次性 dlopen 触发载荷，不是系统库；真机实测删除后正常。失败残留用它做 `cp-clean` 清理

---

## 4. 当前方案（形态 0）

### 4.1 三处补丁

| id | 文件偏移 | 改动 |
|---|---|---|
| `readonly-exec-flag` | `0x000004EC` | `0d 30 a0 e3` → `0f 30 a0 e3`（mov r3,#0xD→#0xF，仅 XN 1→0） |
| `receiver-hook` | `0x003ABB0A` | `30 78 18 b1` → `b0 f3 cb b1`（B.W 0xC63EA4） |
| `uipc-v4-handler` | `0x00B5BEA4` | 884 B 补丁代码（hook 含 `bl osal_msg_size` + `cp_patch_apply`） |

代价：`readonly_data` 整段（约 4.5 MB）变为可执行。相机上没有需要防守的安全边界，可接受。好处：直接改原厂建表调用的标志位，无额外调用、无 L2 表池分配、无运行时状态，确定生效。

### 4.2 补丁后 SHA-256（刷写校验用）

| 基线 | 源 SHA | 补丁后 SHA |
|---|---|---|
| stock | `60a9de1a…` | `58e7157524f910f292bed377d3d1666979b8c3102da6cab88e068f3c7e982ed6` |
| b24 | `f5a47758…` | `42ea9bd331528283888637a42dcdc90aaa2ea9bf49f04de3bb846dda6bc0a408` |
| b14 | `30a59552…` | `9b5290cda76e146c68e349ddf228123d386c4e4224a785c682f2ffd12345df31` |

### 4.3 AP 侧目标 SHA（pilot.so 改名后）

- stock `2ea02f7e…` → `2ae5a9f017a08bc39f3fbabf42943ed31f72f443025846023375868a6d4a578b`
- FL23 `1aaeb8fb…` → `2ec08f52e85cae8bcf008e0a848b5f0408c9959173b3b50c88bf674a0f01a041`

---

## 5. 产物清单

| 文件 | 作用 |
|---|---|
| `Pilot/patch/cp/a7c2_uipc_v4/hook.S` | CP receiver hook（含 `blx r3` 调 osal_msg_size） |
| `Pilot/patch/cp/a7c2_uipc_v4/patch_handler.c` | `cp_patch_apply`，白名单/DACR/读回/状态页 |
| `Pilot/patch/cp/a7c2_uipc_v4/link.ld` | cave 地址、重入地址、`osal_msg_size` 符号 |
| `Pilot/patch/cp/a7c2_uipc_v4/{build.sh,patch.bin,branch.bin}` | 构建脚本与产物（patch.bin 884 B） |
| `work/build_a7c2_cp_patch_adapt.py` | 按任意基线生成形态 0 spec（3 窗口） |
| `work/a7c2_cp_patch_safe{,_b24,_b14}.json` | 三份形态 0 spec |
| `Pilot/patch.a7c2{,-b24,-b14}.json` | 三份 patch map，`cp.patch` 已同步形态 0 |
| `work/make_form1_restore_spec.py` | 从形态 1 dump 生成还原 spec |
| `Pilot/patch/on_camera.py --cp-dump` | 只读导出相机当前 CP 镜像 |
| `Pilot/patch/cp_flash.py` | CP delta 应用，`WRITERS` 按机型选 writer |
| `Pilot/patch/cpdelta_a7c2.so` | A7C II 专用 CP writer |

---

## 6. 刷写过渡流程（相机当前是形态 1）

相机里现在是形态 1，新 map 是形态 0（3 窗口），直接 `cp-install` 会因窗口不匹配被判 `unknown` 而拒绝；直接 `cp-restore` 又清不掉形态 1 独有的 boot-remap 两处窗口。必须先精确还原成原厂：

```bash
cd D:\Code\Sony_Cam_Compare\Pilot

# 1) 只读导出相机当前 CP 镜像到 build/device-state/cp-current-dump.bin
PILOT_SKIP_AUTH_STOP=1 python patch/on_camera.py --cp-dump

# 2) 用 dump 与原厂镜像 diff，生成还原 spec（before=形态1, after=原厂）
cd ..
python work/make_form1_restore_spec.py \
  --current Pilot/build/device-state/cp-current-dump.bin \
  --stock   oldProjects/FlashDir/backup1.4/candidate/cpapp-b.bin \
  --out     work/form1_restore_b14.json
```

把 `work/form1_restore_b14.json` 作为某份 map 的 `cp.patch`（或临时改 `--map` 指向一个只含 cp 段的 map），然后**用 `cp-install`（install 是 before→after）刷回原厂**：

```bash
cd Pilot
PILOT_SKIP_AUTH_STOP=1 python patch/on_camera.py --map <含还原spec的map> --cp-install --yes
```

完成后**完全断电重启**，`--cp-check` 应显示 `original sha256=30a59552…f342`。然后再用正式的 `patch.a7c2-b14.json`（形态 0）走正常 `cp-install`。

清理 staging（每次失败后都可能有残留）：

```bash
PILOT_SKIP_AUTH_STOP=1 python patch/on_camera.py --cp-clean --yes
```

注意：所有认证相关命令当前都要带 `PILOT_SKIP_AUTH_STOP=1`，否则 round 1 后相机会重启。

---

## 7. 验证状态与未闭合项

### 已验证（静态 / host）

- 三份 spec：`pilot_tool.spec` 加载、`S.patch_image` SHA 一致、窗口非重叠、delta payload 1784 B < cap 9392 B
- `cp_flash.load_config` 能加载三份 map，writer 均选 `cpdelta_a7c2.so`
- host 实测：`length=20` 时探测返回 `BAD_WIDTH(7)` 且写状态页；v4 写帧 `OK(0)`
- IDA 静态：hook/handler/stub 的 A32/Thumb 解码、跳转目标正确

### 未验证（真机）

- **形态 0 的 XN 标志改动是否真让 cave 可执行**（形态 1 已证明静态正确不等于真机生效）
- DACR manager 绕过 AP 检查实际可写
- 状态页写与 `cp_uipc_wait_ack` 的配合
- 整条 uipc 写通道在真机上的端到端行为

刷写前务必保留 `Pilot/build/device-state/cp-backups/` 下的整镜像备份；先还原到原厂、确认 `cp-check` 正常，再刷形态 0；刷后断电重启并先确认开机与基本拍摄功能，再测写通道。

---

## 8. 结论

1. 补丁偏移、跳转编码、handler 逻辑此前复核是正确的；真正的问题是 **cave 落在 XN=1 段**。
2. 形态 1 的开机重映射真机失败，不能依赖；改用形态 0 直接翻 XN 标志，是最简单确定生效的办法。
3. `osal_msg_size` 已定位在 CP 侧 `0x00BEC28E`，恢复调用后探测帧能正确返回 `BAD_WIDTH(7)`，v4 通道判定链路闭合。
4. 当前三份形态 0 spec 与 map 已全部生成、校验通过；**尚未真机验证**，且相机需先从形态 1 还原到原厂。
