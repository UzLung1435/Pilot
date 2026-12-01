# a7c2_native/ — 旧 A7C II 菜单后端（保留，不再默认构建）

2026-12-01 起，`modules/menu_ui` 的默认 A7C II 后端是
[`../pilot_menu_ui_a7c2.c`](../pilot_menu_ui_a7c2.c)，它按 Himpq 的
「GOT 级截取 + 克隆表修正 + 能力服务」架构重写。本目录是
2026-11 月的旧实现，**完整保留用于对照和回溯**，但默认不再参与链接。

## 它做过什么

从 `work/menu_ui_a7c2/ref/`（源自 a7c2-re `firmware_abi/`）引入
`menu_api.c` 语义树、`a7c2_201_menu.c` / `a7c2_201_menu_list.inc` 运行时
后端与 `pilot_native_model.c` 业务模型，由
`pilot_menu_ui_a7c2_legacy.c::install_native_menu()` 装配，用
`PilotApi.memory_read/memory_patch` 做 guarded 写。

19 轮 qemu 迭代修掉了近址跳板分配、代码页 X 权限、libObj `setString`
偏移、语义树容量与句柄、open_screen 参数顺序、无限自递归等问题。
`A7C2_PORT_STATUS.history.md` 记录了全过程。

## 为什么停

内部链路（安装成功、`MENU_API_ROW item=0x601`、下钻、Enable 写盘、
`MENU_API_TEXT` 命中、Menu 返回）在 qemu 日志里都正确，但**用户目视
详情页始终不显示**。根因收敛到呈现层：自建 0x2CB item-list 渲染链
与原生 setting 页（`0xD4`）是两套系统；而 inline prologue hook +
自建语义树本身也偏离了 Himpq 的指针级架构。

## 还能怎么用

```bash
PILOT_MODEL=a7c2 PILOT_A7C2_BACKEND=legacy \
  bash modules/menu_ui/build.sh build/MNUI.a7c2.legacy.so
```

它仍会导出 `pilot_ui_get_capabilities_v1` / `pilot_ui_get_model_v1`
（能力位只标注入口/模块列表/选项/RID 覆盖，不含详情页），
以便同一套依赖契约下做 A/B 对照。

a7c2-re 的直达页路线（`0x601` → 7 行 depth=1）在它自己的隔离 VM 里
是实测通过的；若要把该路线接回新后端，应把本目录里的运行时缓存部分
作为「第 5 段」移植过去，而不是整包替换（历史日志 `run-hu_qpowh` /
`run-kotsrh5b` 已证明整包替换会破坏本环境必需的运行时修复）。

## 注意

`offsets_a7c2.h` 末尾有一组 `APPFW_*` 兼容别名，专门给
`pilot_menu_ui_a7c2_legacy.c` 使用，避免维护第二份会漂移的偏移清单。
不要把别名当成新点位的来源；新点位全部是 `A7C2_*` 前缀，
由 `verify_a7c2_offsets.py` 校验。
