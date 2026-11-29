# A7 C II (ILCE-7CM2 2.01) 的 CP 补丁

这个目录给 A7 C II 的 CP 固件加一条 **uipc v4 写入通道**，结构与
`patch/cp/uipc_v4/`（A6700）一致，只把地址换成 A7 C II 2.01 的值。

## 它解决什么

`PilotCpMemApi` 的读路径走 `/dev/pcidma`（`ioctl 0x40185001`），不依赖 CP 补丁。
**写** CP 的 RAM 需要 CP 侧有一个能接收帧并落地的处理函数，原厂固件没有，
所以要在 CP 里插一个：

```
主机 pilot_cp_mem.c           CP 固件
  osal uipc route 0x90030001 → cmd 0x7E → cp_receiver_hook
                                             ├ 非 0x7E：原样放行
                                             ├ 0x00    ：原样放行
                                             └ 0x7E    ：cp_patch_apply(msg)
```

## 两个补丁窗口

| 名称 | 文件偏移 | VA | 改动 |
| --- | --- | --- | --- |
| `receiver-hook` | `0x003ABB0A` | `0x004B3B0A` | `30 78 18 b1` → `b0 f3 cb b1`（`b.w 0x00C63EA4`） |
| `uipc-v4-handler` | `0x00B5BEA4` | `0x00C63EA4` | 884 字节零 → 补丁代码 |

`0x003ABB0A` 处原本是 `ldrb r0,[r6]; cbz r0,0x4B3B16`，与 A6700 的
`0x0039FE52` 是同一个函数形状（`cmp r0,#5` / `cmp r0,#2` 两条分支、末尾
`movs r0,#38; blx free`）。镜像里 `30 78 18 b1` 只有这一处。

`0x00C63EA4` 之后 884 字节在镜像里全零，且落在 A6700 用过的 CODE 窗口
（`0x00128000..0x011D8000`）之内；A6700 用的是 `0x00C12D68`，那一段在
A7 C II 上不是零区。

## 与 A6700 版本的差异

**cave 与 self 窗口全部换址**（见上表）。`pilot_cp_mem.c` 里
`#ifdef PILOT_MODEL_A7C2` 会切到新值。

`osal_msg_size` 已定位：它在 **CP 镜像**（不是 appFw，后者只是 `UND` 引用），
A7 C II 上位于 VA `0x00BEC28E`（文件 `0x00AE428E`），与 A6700 的
`0x00BCFE2E` 逐字节相同（`ldr r0,[r0,#-8]`；空指针返回 `0xFFFFFC00`）。
hook 已恢复调用它，把真实帧长传给 `cp_patch_apply`。这样 20 字节的
`size=0` 探测帧会走到 `classify_range(dst,0)` 并回 `BAD_WIDTH(7)`，
主机才能判定 v4 固件、code RAM 写通道才可用。`patch_handler.c` 里的
`length==0` 分支只作防御性保留（直接调用时兜底），正常路径不再使用。

注意 hook 里用 `movw/movt r3,#0x00BEC28F` + `blx r3` 调用：link.ld 的
绝对符号会被 GNU ld 误判为 ARM 目标、生成 `blx 0xBEC28C`（切 ARM 状态）
导致 CP 崩溃。带 Thumb 位的寄存器 `blx` 才能正确落在 `0x00BEC28E`。

## 构建

```sh
bash patch/cp/a7c2_uipc_v4/build.sh
```

用 `arm-linux-gnueabi-gcc`（Thumb，cortex-a9，freestanding），产物：

- `patch.bin` 884 B —— 写到 `0x00B5BEA4`
- `branch.bin` 4 B = `b0 f3 cb b1` —— 写到 `0x003ABB0A`

`branch.bin` 由 `hook_branch.S` + `branch.ld` 生成。注意 `.align 2` 会在
`b.w` 前塞 2 字节填充、把目标地址算错，必须用 `.align 1`。

生成 `patch.a7c2.json` 的 `cp` 段：

```sh
python patch/cp/a7c2_uipc_v4/gen_patch.py \
    --cpapp <原厂 cpapp-b.bin> --out /tmp/cp.json
```

脚本会逐字节核对 hook 处的原值、cave 是否全零、`branch.bin` 是否等于
`b0 f3 cb b1`，然后写出 `cp.patch`（`kind=file`、`component=cpapp-b.bin`、
`sha256=60a9de1a…`→`patched_sha256=348bbbc1…`）。把结果整体放进
`patch.a7c2.json` 的 `cp.patch` 即可。

## 刷写与回滚

```sh
python patch/on_camera.py --cp-check    # 只读，判断 original/installed
python patch/on_camera.py --cp-install  # 写入并整镜像回读校验
python patch/on_camera.py --cp-restore  # 还原
```

写入走 `cpdelta.so`（与 A6700 同一份，`A6700D01` 是 delta 格式标识，不是机型）。
完成后必须**断电重启**相机，CP 才会从新镜像启动。刷写前脚本会先把整个
`cpapp-b.bin` 备份到 `work/cp-backups/`。

## 还没验证的部分

- `cp_patch_apply` 的 `DATA` 窗口沿用 A6700 的 `0x011DA000..0x01ACF674`，
  `CODE` 窗口沿用 `0x00128000..0x011D8000`。A7 C II 的 CP 镜像只有
  18,090,880 B（VA 上界 `0x1248B80`），这两条边界是照 A6700 搬的，没有实测
  过 A7 C II 自己映射到了哪里 —— 如果以后要写这个范围之外的目标，先量出来
  再放宽。
- 补丁代码只做了静态验证（`arm-linux-gnueabi-objdump` 反汇编目标地址、符号表、
  cave 全零、`branch.bin` 编码），**没有在相机上跑过**。
- `STATUS_VA 0x00C64180` 是补丁自己写的状态页（`'PTCH'` 魔数），
  `cp_uipc_probe_v4_locked()` 用 `SELF_END` 发 size=0 探测帧来区分 v4 固件。

## 追加：开机单页重映射（形态 1，当前 spec）

CP 头表把 `0xC30000..0x10C6B84` 标成 `readonly_data`，引导区建表时用
`r3=0xD` 映射，L2 small-page 描述符为 `0x63F`（bit0 XN=1）。原 cave
`0xC63EA4` 正落在这段里，**不重映射则第一次 `B.W` 就取指异常**，和跨页无关。

当前 spec 增加了两处引导期补丁，只放开 cave 覆盖的两页：

| id | 文件偏移 | 改动 |
| --- | --- | --- |
| `boot-remap-hook` | `0x000004F4` | `ldr r2,[r4,#0x13c]` → `bl 0xC65E00` |
| `boot-remap-stub` | `0x00B5DE00` | 52 B ARM stub，调原建表函数 `0x108768` 把 `VA 0xC63000..0xC65000` 以 `r3=0xF` 重映射 |

stub 位于 cave 零区尾部、handler 之后；全局唯一的 `bl 0x108070`
（MMU 使能）在 `0x108728`，所以 stub 在 MMU 开启前执行，无需 TLB 同步。
stub 保存 caller-saved 寄存器，从原 `[sp,#0xc]` 读当前 PA-base 选择值，
调用建表函数后恢复寄存器、补回被替换的 `ldr`，再返回原流程。

完整 spec：`work/a7c2_cp_patch_safe.json`，已同步到
`Pilot/patch.a7c2.json` 的 `cp.patch`；补丁后 SHA-256
`348bbbc1d5ba05dd6698bf58cff0be59275e5050475a622882826ff5f756b77d`（stock）；
b14 基线 `30a59552…` 的补丁后 SHA 为 `c529c28af4fe684d971516b66d8c7adb122a69a2afd9f513ff2276dae6f9c740`，
b24 基线 `f5a47758…` 为 `674fd8005f81bb3ca2a3112376f1f5c16db3f7e27417809f14754448403e86e3`。
构建脚本：`work/build_a7c2_cp_patch_safe.py`；汇编码在
`tmp/bootremap_hook.S` / `tmp/bootremap_stub.S`。仍未实机验证。

## AP 侧 DSO 文件名

A7 C II 现在也使用通用文件名 `/usr/lib/pilot.so`，不再使用
`pilot_a7c2.so`；机型的身份隔离由导出符号 `pilot_a7c2_v1_marker` /
`pilot_module_model_a7c2` 完成，与文件名无关。AP island slot `0x400`
写入的是 `/usr/lib/pilot.so`。

因此 AP 刷写必须用 A7 C II 专用 writer：

```sh
PILOT_CC=aarch64-linux-gnu-gcc bash patch/build_pilot_ap_flash_a7c2.sh
```

产物 `patch/pilot_ap_flash_a7c2.so` 内部写 `/usr/lib/pilot.so`，结果头是
`A7C2PILOTFLASH\n`。通用 `patch/pilot_ap_flash.so` 写 `/usr/lib/pilot.so`
但回 `A6700PILOTFLASH\n`，用于 A6700，不能用于 A7 C II map。

`prepare-ap` / `flash install` 都要显式传这个 writer：

```sh
python tools/pilot.py flash prepare-ap --map .\patch.a7c2-b14.json \
  --pilot .\build\pilot_a7c2.so \
  --writer .\patch\pilot_ap_flash_a7c2.so \
  --output-dir .\ap-plan-pilotso

python tools/pilot.py flash install --map .\patch.a7c2-b14.json \
  --pilot .\ap-plan-pilotso\pilot.so \
  --writer .\ap-plan-pilotso\pilot_ap_flash.so --yes
```

改文件名后 AP 目标 SHA 变为 `2ae5a9f017a08bc39f3fbabf42943ed31f72f443025846023375868a6d4a578b`
（stock 基线）；FL23 profile 的目标 SHA 为
`2ec08f52e85cae8bcf008e0a848b5f0408c9959173b3b50c88bf674a0f01a041`。
以 `preflight-report.json` 实际输出为准。CP 补丁不受影响。
