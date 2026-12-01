# Pilot 通用 Hook API 设计方案（仅设计，未实现）

状态：**设计稿**，等待确认后再落地。本文不修改现有代码。

## 1. 背景

Pilot 目前没有通用的 `register_hook()`。所谓 “hook” 在现有模块里都是模块自己实现的：

- `modules/pilot_canvas/canvas_core.c`：`canvas_patch_appfw_got()` / `canvas_patch_exact_got()`，底层用 `api->memory_patch()` 改 appFw 的 GOT 表项，真实函数用 `dlsym(RTLD_DEFAULT, ...)` 取。
- `modules/a7c2_open_gate/dsq_menu.c`：把 appFw 菜单对象里的 20 个函数指针改成自建代码块的地址。这与 GOT hook 属于同一类：**改已有的函数指针槽**，不改指令。
- `patch/pilot_memory.c::pilot_memory_patch_impl()` 是唯一的通用注入原语：限定 appFw PT_LOAD 段、单次 ≤64 B、校验 expected、`mprotect` 写入、清指令缓存、恢复保护。

因此“做一个通用 hook API”有两层含义，必须分开：

1. **托管函数指针 / GOT hook**：统一管理“读旧值 → 校验 → 写新值 → 记录 → 还原”。风险低，覆盖现有 99% 需求。
2. **指令级 inline hook**：在函数序言插跳转和 trampoline。风险高，当前没有需求。

本方案只做第 1 层；第 2 层单列在 §8。

## 2. 目标与非目标

### 目标

- 给模块一个稳定、可审计的 hook 接口，替代各模块手写的 GOT patch。
- 保持现有 `PilotApi` ABI 兼容（追加字段，不改动已有字段）。
- 支持幂等安装、失败回滚、模块退出时统一还原。
- 与现有 `memory_patch` 共用同一套安全约束，不绕过段检查和长度检查。
- host 测试可模拟，不需要真机即可验证逻辑。

### 非目标

- 不在本方案中支持任意函数序言 inline hook。
- 不做跨模块的 hook 依赖管理（例如 A 模块 hook 的函数被 B 模块再次 hook 的链式顺序）。
- 不改变 DSQ 菜单的业务数据：行文本、flag、树值等仍用普通受控 patch，只有函数指针槽走 hook API。
- 不引入新的动态符号版本要求（相机 glibc 2.25）。

## 3. API 形态

### 3.1 新增 feature flag

在 `patch/pilot.h`：

```c
#define PILOT_FEATURE_HOOKS (1u << 5)   /* 具体 bit 取当前未占用值 */
```

`pilot_api_for_module()` 在 `patch/pilot_api.c` 中给模块挂上 `hooks` 字段并设置该 flag。

### 3.2 追加到 `PilotApi`

只能**追加**在结构体末尾，老模块用旧头编译时 `sizeof(PilotApi)` 更小，现有检查 `api->struct_size < sizeof(PilotApi)` 仍然通过；新模块遇到老框架时因 flag 缺失而降级。

```c
typedef struct PilotApi {
    /* ... 现有字段保持不变 ... */
    const PilotHookApi *hooks;          /* 新增，放在末尾 */
} PilotApi;
```

### 3.3 新接口

```c
typedef struct PilotHook PilotHook;     /* 不透明句柄 */

typedef struct PilotHookApi {
    uint32_t struct_size;

    /* GOT 槽：slot_va 是 appFw 里的 GOT 项地址（VA，不是文件偏移）。
     * expected_target 为 0 时不校验旧目标，否则必须等于当前 8 字节值。
     * replacement 是新函数地址。 */
    PilotStatus (*got)(const PilotApi *api, uintptr_t slot_va,
                       uintptr_t expected_target, void *replacement,
                       PilotHook **out);

    /* 数据对象里的函数指针槽：行为与 got 相同，语义上用于菜单对象、
     * vtable 副本等非 GOT 位置。 */
    PilotStatus (*data_ptr)(const PilotApi *api, uintptr_t slot_va,
                            uintptr_t expected_target, void *replacement,
                            PilotHook **out);

    /* 通用受控 patch：expected/replacement/len 语义同 memory_patch，
     * 额外纳入句柄管理，可被 release 还原。len <= 64。 */
    PilotStatus (*code_patch)(const PilotApi *api, uintptr_t va,
                              const void *expected, const void *replacement,
                              size_t len, PilotHook **out);

    /* 还原本句柄安装时的原始字节，并释放句柄。 */
    PilotStatus (*release)(PilotHook *hook);

    /* 一次性还原当前模块安装的所有 hook（模块退出/重载时兜底）。 */
    PilotStatus (*release_all)(const PilotApi *api);
} PilotHookApi;
```

调用约束：

- 模块必须检查 `api->feature_flags & PILOT_FEATURE_HOOKS` 且 `api->hooks != NULL`。
- `got` / `data_ptr` 只接受 8 字节槽位；`expected_target` 为 0 表示“接受任意旧值”，仅用于确定新值，不用于安全校验。
- `code_patch` 仍受 `memory_patch` 的 appFw 段限制。
- `release` 是幂等的：同一句柄重复调用只还原一次。

## 4. 实现设计

### 4.1 文件

- 新增 `patch/pilot_hooks.c`：实现上述 API。
- 修改 `patch/pilot.h`、`patch/pilot_internal.h`、`patch/pilot_api.c`。
- 修改 `sdk/pilot_mod_util.h`：可选地提供 `pm_hook_*()` 静态包装，方便模块调用。

### 4.2 句柄结构

```c
struct PilotHook {
    struct PilotHook *next;       /* 每模块链表 */
    const PilotApi *owner;        /* 归属模块，用于 release_all */
    uintptr_t va;
    uint8_t expected[64];
    uint8_t original[64];
    uint8_t replacement[64];
    size_t len;
    int installed;
};
```

注册表按模块上下文分组（复用 `pilot_api_for_module(stem, ...)` 已有的模块私有上下文）。全局一把 `pthread_mutex_t`，与 `pilot_memory.c` 的 `memory_patch_lock` 分开，避免回调死锁。

### 4.3 安装流程

1. 参数校验：`api`、`hooks`、`out` 非空；`len` 为 8 或 ≤64；句柄内存分配成功。
2. `api->memory_read(va, original, len)` 读当前值。
3. 若调用方给了 `expected`：
   - `got`/`data_ptr`：`expected_target != 0` 时比较 `original` 与 8 字节目标；
   - `code_patch`：比较 `original` 与 `expected`。
   - 不匹配返回 `PILOT_STATUS_CONFLICT`，不写任何字节。
4. 若 `memcmp(original, replacement, len) == 0`：认为已安装，填充一个 `installed=1` 但无需写的句柄，返回成功（幂等）。
5. `api->memory_patch(va, original, replacement, len)`。
6. 再次 `memory_read` 回读校验，失败则尝试用 `original` 写回并返回错误。
7. 挂入链表，输出句柄。

### 4.4 还原流程

`release(hook)`：

1. 加锁，若 `!installed` 直接返回 OK。
2. 读当前值：若已是 `original`，跳过写入；若既不是 `original` 也不是 `replacement`，返回 `PILOT_STATUS_CONFLICT` 并保留句柄，避免覆盖别人的修改。
3. `memory_patch(va, replacement_or_current, original, len)`。
4. 回读校验；成功则标记 `installed=0`，从链表摘除并释放。

`release_all(api)` 按安装的逆序调用 `release`。

### 4.5 与现有模块的关系

- `canvas_core.c` 的两个函数改为薄包装，调用 `api->hooks->got()`；保留原函数名以免大改调用点。
- `dsq_menu.c` 的 20 个 `pb_ptr` 写入改用 `data_ptr()`；其余 seg0/data/tree 写入改用 `code_patch()` 托管，但业务流程与回滚顺序不变。
- `a7c2_open_gate` 的 CP 写入不走本 API（CP 地址不在 appFw 段内），继续用 `cp_mem->patch`。

## 5. ABI 与兼容

- `PILOT_ABI_VERSION` **不升主版本**；只追加 `PilotApi` 字段和 feature flag。
- 老模块：旧头里 `sizeof(PilotApi)` 较小，框架传入更大 `struct_size`，老模块的 `<` 检查通过，`hooks` 字段不存在也无所谓。
- 新模块 + 老框架：`struct_size` 较小，新模块的 `api->struct_size < sizeof(PilotApi)` 检查失败，按现有约定返回 `PILOT_STATUS_UNSUPPORTED` 或优雅降级。
- 新 API 自身有 `struct_size`，便于以后继续追加。

## 6. 测试计划

新增 `patch/tests/hook_api_host.c`，用假 `PilotApi` 模拟 appFw 内存：

1. 安装成功且回读正确；
2. 重复安装幂等，不产生第二次写入；
3. `expected` 不匹配时零写入并返回 CONFLICT；
4. `release` 还原原始字节，重复 `release` 无副作用；
5. `release` 时槽位被第三方改动 → CONFLICT，不覆盖；
6. `release_all` 逆序还原多个 hook；
7. 缺 feature flag 时模块优雅降级；
8. 长度 >64、非 appFw 地址等边界返回正确错误。

现有 host 测试仍需全绿，尤其是 `a7c2_open_gate` 的 DSQ apply/putback 与 `pilot_canvas` 的既有行为。

## 7. 风险与限制

- 只保证**单槽位**的原子性；多槽位切换（如 DSQ 的 20 个指针）仍需模块自己按业务顺序处理失败回滚。
- 不解决 hook 函数本身的重入/递归问题，由模块自行加 guard。
- 不校验 `replacement` 是否可执行；模块需保证目标函数地址有效。
- 模块被卸载而 hook 未 release 时，appFw 会保留指向已卸载 DSO 的指针。框架应提供 `release_all` 兜底，但模块仍应在退出路径主动调用。
- PILOT_FUSE 隔离机制与 hook 注册表无直接交互；坏包被隔离时模块不会被加载。

## 8. 未来：指令级 inline hook（不在本方案内）

若以后确实需要 hook 任意函数，需要单独设计，至少包含：

- AArch64 短跳转 `b`（±128 MB）或 `ldr x16, #imm; br x16` 长跳转的 trampoline 分配策略；
- 序言中被覆盖指令的搬迁与 PC 相对指令（`adrp`/`adr`/`bl`/`b.cond`）重定位；
- `__builtin___clear_cache` 与 `ic iallu` 缓存一致性；
- 修改正在执行的函数时的并发安全（暂停相关线程或选安全点）；
- x16/x17 IP0/IP1 与条件码的保存恢复；
- 变参函数和返回路径无法通用转发，必须为每种签名写 wrapper；
- 递归调用检测与最大嵌套深度限制。

这部分工作量和风险都远大于当前需求，建议只有在出现“必须 hook 没有函数指针槽的函数”这一明确场景时再立项。

## 9. 建议的落地顺序

1. 实现 `PilotHookApi` 与 host 测试（不改任何现有模块行为）。
2. 把 `pilot_canvas` 的 GOT patch 迁过去，验证既有画布功能不变。
3. 把 `dsq_menu.c` 的指针写入迁到 `data_ptr()`/`code_patch()`，保持 DSQ host 测试全绿。
4. 真机回归：open gate 五步 + DSQ 菜单 + canvas 按键。
5. 再评估是否需要 §8。

## 10. 待你确认

- 是否接受“先做托管函数指针/GOT hook，不做 inline hook”的边界？
- 是否要把 `dsq_menu.c` 也迁入新 API，还是只迁 `pilot_canvas` 作为首个试点？
- `PilotHookApi` 是追加到 `PilotApi`，还是作为独立 `dlsym` 全局符号导出？本方案推荐前者。
