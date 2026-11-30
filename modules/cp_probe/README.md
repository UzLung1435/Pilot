# cp_probe —— CP 只读内存探测模块

给 ILCE-7CM2（A7 C II，2.01）用的 Pilot 模块：通过 `/dev/pcidma` **只读**访问
CP 内存，把"补丁该放哪、XN 到底是不是 1、cave 运行时是否还空着、相机现在装的是
哪一版"这些问题变成日志里的实测值，而不是静态推理。

不写 CP 内存，不发 uipc 帧，不需要 CP 补丁。

## 为什么需要它

`Pilot/docs/A7C2-CP-PATCH-STATUS.md` 和复核报告
`Pilot/docs/A7C2-CP-PATCH-REVIEW.md` 的结论最初全是静态证据：

- `0xD→0xF` 是否真的让 cave 可执行，只能从引导区反汇编推；
- cave `0xC63EA4..0xC65F24` 运行时是不是仍全零，只能看静态镜像；
- 状态页有没有和 handler 代码重叠，也需要拿运行时版本来对；
- 相机当前跑的是原厂、形态 0 还是形态 1，只能靠 `cp-check` 的 SHA 猜。

读通道在 AP 侧，CP 不需要配合，所以这些都能在相机运行时直接读出来。
本模块就是为此写的，并已在真机上定位出"状态页覆盖 handler"和"形态 1 残留"
两个实际问题（见 §实测结果）。

## 它测什么

一次 `pilot_module_init()` 里按顺序做：

1. **地址域校准**（`calib A/B`）
   用两个字节精确的锚点判断 `/dev/pcidma` 要的是裸 CP 地址还是
   `0x800000000 | 地址` 远端窗口：
   - `0x108000`：boot 头 `04 10 9f e5`（identity，任何形态都能读）；
   - `0xC63E64`：cave 前面那段只读 Thumb 代码（16 字节，三份基线一致）。
   实测两种形式都能命中——驱动只看低 32 位，选 `local` 即可。

2. **段头**（`seg-hdr`）
   读 `0x128000` 的 0x17C 字节头：`entry=00619ea0 code.size=00b07490
   ro.size=00496b84`。

3. **flag 补丁**（`flag-patch`）
   读 `0x1084EC`：
   - `mov r3,#0xD (stock)` → readonly_data 段按 XN=1 建表；
   - `mov r3,#0xF (form0)` → 形态 0 已打，readonly 段可执行。

4. **形态 1 boot hook**（`boot-remap`）
   读 `0x1084F4`：
   - `stock (ldr r2,[r4,#0x13c])` → 没有形态 1 的重映射 hook；
   - `bl` → 形态 1 残留，`0xC65E00` 会有 52 B stub。

5. **receiver hook**（`hook`）
   读 `0x4B3B0A` 4 字节：`stock`（`30 78 18 b1`）/ `hooked`（`b0 f3 cb b1`）/
   `other`。形态 0 和形态 1 共用这一处，所以只叫 `hooked`。

6. **`osal_msg_size`**（`osal_msg_size`）
   读 `0xBEC28E` 8 字节，正常为 `10 b1 50 f8 08 0c 70 47`。

7. **handler 版本**（`cave-version`）
   读 cave+`0x12`：形态 0 是 `movw/movt osal_msg_size`（`4c f2 8f 23 ...`），
   其它字节说明 handler 不是这一版。

8. **cave 占用**（`cave`）
   把 `0xC63EA4..0xC65F24` 全部 8,320 字节读完，并分成 patch 区（前 884 B）
   与尾部：
   - `all zero -- free` → 整段空闲；
   - `head is patch.bin ... patch[0..884)=828 tail=0` → 补丁代码完整、尾部干净；
   - `tail nonzero first=+xxxx (...)` → 尾部有运行时数据，会逐条列出偏移，
     换 cave 或避开这些位置。

9. **状态页**（`status` 与 `next-status`）
   - `status 0x00C64180`：旧状态槽，正常应是 `42 88 41 68`（handler 代码，
     说明从未被状态写入碰过）；出现 `PTCH` 说明旧补丁在跑；
   - `next-status 0x00C64220`：修复后的状态槽，`free` 表示可用。

10. **活页表**（`page`）
    引导代码把 L1 表基址放在全局 `0x108F1C`、L2 池基址放在 `0x108D98`
    （建表函数 `0x108848` 读它）。模块读这两个值后走 L1→L2，对
    `0x4B3B0A`、`0xC63EA4`、`0xC64180`、`0x128000` 各打印一行：

    ```
    page cave va=00c63ea4 l1[00c]=01b8c411 dom=0 | l2[63]@01b8c58c=00c6363e
              xn=0 b=1 c=1 ap2/1/0=111 tex=0 ng=0 EXEC
    ```

    原厂应为 `xn=1 NOEXEC`，形态 0 打完后同一页变成 `xn=0 EXEC`。
    `ap2/1/0=111` 表示 AP=111（RO），写状态页要靠 DACR manager。

## 可选扫描

`/pilot/modules/cp_probe/config.txt`：

```json
{
  "scan_zero_pages": 0,
  "samples": 1
}
```

- `scan_zero_pages: 1` —— 把 readonly-data 整段（`0xC30000..0x10C6B84`，
  4.5 MiB，1152 页）扫一遍，列出所有全零页区间。用来在 cave 被占用时找替代
  cave，也可以确认 `0xC64218..0xC65F24` 这段在运行时是否真的空着。
  会让模块 init 多几百毫秒。
- `samples: N` —— 对 cave 头 64 字节连续采样 N 次（间隔 200 ms），统计变化次数。
  用来判断那块是不是"偶尔被用"而不是"一直空"。

## 构建

需要 aarch64 交叉 gcc + sysroot（与 `modules/pilot_canvas/build.sh` 相同）：

```sh
cd Pilot
PILOT_MODEL=a7c2 \
PILOT_SYSROOT=/path/to/a7c2-sysroot \
PILOT_CC=aarch64-linux-gnu-gcc \
bash modules/cp_probe/build.sh
# 产物 build/cp_probe.so
```

WSL 里 `work/pilot-a7c2/sysroot` 当前是指向主机的链接（glibc 2.43 头），
本模块只用 `stdint/stdio/string`，不触发 `__isoc23_*` 重定向，所以能正常
编出兼容相机 glibc 2.25 的 DSO；构建脚本仍会检查 AArch64、动态符号
`pilot_module_init` / `pilot_module_model_a7c2`。

## 部署

1. 把 `cp_probe.so` 放到 SD 卡 `/pilot/`。
2. 在 `/pilot/modules.txt` 的 `modules` 数组里加一项（保留其它条目和顺序）：

   ```json
   {
     "modules": [
       "cp_probe.so"
     ]
   }
   ```

3. 开机后 Pilot 会加载模块并执行 init。日志在：

   - 模块日志：`/pilot/modules/cp_probe/module.log`
   - 主日志：`/pilot/log.txt`

   `module.log` 是**追加写**，多次开机会累积；看最后一段即可。

4. 想改配置时把 `config.example.txt` 复制成
   `/pilot/modules/cp_probe/config.txt` 再改。

## 实测结果（2026-11-30，b14 基线，形态 0 + 校正窗口）

```
flag-patch: 001084ec = mov r3,#0xF (form0, readonly_data XN=0)
boot-remap: 001084f4 = stock (ldr r2,[r4,#0x13c]) -- no form1 hook
hook: 004b3b0a bytes=b0f3cbb1 state=hooked
osal_msg_size: 00bec28e bytes=10b150f8080c7047
cave-version: +12 = movw/movt osal_msg_size (form0 handler)
cave: head=30787e28 nonzero=828 patch[0..884)=828 tail=0
status: 00c64180 magic=68418842 (handler-code (ldrh/ldr: never written))
next-status: 00c64220 free (candidate status page)
page cave ... l2[63]@01b8c58c=00c6363e xn=0 ... EXEC
```

这组读数直接给出了几个关键结论：`0xD→0xF` 在真机生效、cave 可执行、
形态 1 残留已清、状态页该往 `0xC64220` 放。原厂基线的对照是
`flag-patch 0xD` / `page cave xn=1 NOEXEC` / `cave all zero`。

## 日志判读

| 日志 | 含义 |
|---|---|
| `calib: selected local` | 驱动吃裸 CP 地址（低 32 位），`pilot_cp_mem.c` 直接用 `0x...` 正确 |
| `flag-patch: ... #0xF` | 形态 0 已打；`#0xD` 是原厂 |
| `boot-remap: ... stock` | 没有形态 1 的 boot hook |
| `boot-remap: ... bl` | 形态 1 残留，`0xC65E00` 有 stub |
| `hook: ... state=hooked` | receiver hook 已打 |
| `cave: all zero -- free` | 整段空闲 |
| `cave: ... tail=0` | 补丁区完整、尾部干净 |
| `cave: tail nonzero ...` | 尾部被运行时写过，按偏移避开 |
| `status 0xC64180 = 42884168` | 旧状态槽仍是代码（正确） |
| `status 0xC64180 = 50544348` | 旧补丁在用旧状态槽（该升级） |
| `next-status 0xC64220 free` | 修复后的状态槽可用 |
| `page cave ... xn=1 NOEXEC` | 原厂 XN=1 |
| `page cave ... xn=0 EXEC` | cave 可执行（flag 或重映射生效） |
| `ap2/1/0=111` | AP=RO，写状态页必须走 DACR manager |

## 限制与风险

- **只读**：没有任何 `cp_mem` 写调用，不会改变 CP 状态，不会触发补丁逻辑。
- **cache 不一致**：CP 的 cacheable 页可能把新数据留在 cache 里，DMA 读到旧值。
  对代码段、页表、只读数据基本无影响；对 heap/RTOS 活对象要以两次采样是否
  一致来判断。
- **地址域**：实测 `0x800000000|addr` 与裸地址读到相同内容（驱动只看低 32 位）。
- **读失败不是崩溃**：`cp_mem->read` 返回非 0 只在日志里记一行，继续下一个探针。
- 模块不校验镜像完整性，也不写 SD（只有日志）。

## 宿主侧自测

不需要相机，用本地原厂镜像伪造 CP 物理内存跑一遍逻辑：

```sh
cd Pilot/modules/cp_probe
gcc -std=c11 -O1 -Wall -Wextra -Werror -DPILOT_MODEL_A7C2 \
    -I ../../patch test_host.c pilot_cp_probe.c -o /tmp/test_host
/tmp/test_host ../../oldProjects/FlashDir/backup1.4/candidate/cpapp-b.bin
```

`test_host.c` 里构造了一张 L1/L2 表（cave 页 `0x63F`、hook 页 `0x63E`）。
正确输出应包含：

```
calib: selected local
hook: 004b3b0a bytes=307818b1 state=stock
cave: all zero (len=8320) -- free
page cave ... l2[63]@...=0000063f xn=1 ... NOEXEC
page hook ... l2[b3]@...=0000063e xn=0 ... EXEC
```
