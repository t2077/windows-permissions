---
name: windows-permissions
description: 锁定 / 解锁 Windows、查询锁定状态、锁屏状态下截图。
---

# Windows 自动解锁

供运行在本机的 AI 或自动化程序使用：锁定、解锁、查询状态、截图。

## 1. 锁屏

- 立即锁屏，等同于按下 Win+L
- 不需要管理员权限
- 执行后校验结果，未锁上则报失败

## 2. 解锁

- 使用本机的登录 PIN
- 自动在登录界面输入，把屏幕解开
- 找不到输入框时不会输入任何字符

## 3. 查状态

- 输出已锁定或已解锁

## 4. 截图

- 抓取全部显示器，各存一张
- 指定程序时只抓该程序的窗口
- 锁屏状态下同样可以截图

## 5. 安装

- 安装了常驻任务时，解锁不请求管理员确认
- 没有安装时，解锁需要 UAC 设为不提示直接提升才能成功；默认设置会请求确认，锁屏期间无人能够确认

## 6. 做不到什么

- 睡眠和休眠状态下无法解锁
- 凭据绑定当前机器，换机器或重装系统后需要重新设置

# 参考

给脚本和调用方的精确形式。

## 调用

```
%USERPROFILE%\.claude\skills\windows-permissions\scripts\windows-permissions.cmd <command> [options]
```

## 命令

| command | options | stdout | exit |
|---|---|---|---|
| `status` | `-Quiet` `-Json` | `LOCKED` / `UNLOCKED` / `unknown`；`-Json` 输出 `{"state":"…","locked":true\|false}`；`-Quiet` 无输出 | 0 已解锁，1 已锁定 |
| `lock` | — | `LOCKED` | 0 已锁上，1 未锁上 |
| `unlock` | `-TimeoutSec <n>`，默认 15 | `UNLOCKED` / `FAILED: still locked` | 0 已解开，1 未解开 |
| `wait` | `-TimeoutSec <n>`，默认 15 | `UNLOCKED` / `TIMEOUT` | 0 已解开，1 超时 |
| `secret` | `<PIN>` | `stored` / `FAILED` | 0 已写入，1 失败 |
| `fastunlock` | `-TimeoutSec <n>` | `UNLOCKED` / `FAILED: ...` | 0 / 1 |
| `install` | — | `installed` | 0 / 1 |
| `uninstall` | — | `removed` | 0 / 1 |
| `shot` | `-Monitor <n>` `-Process <name>` `-TitleLike <text>` `-Out <path>` | 图片路径 | 0 已保存，1 失败 |

`shot` 不指定 `-Process` 时抓屏幕，指定时抓该程序的窗口。

抓屏幕时，有多个显示器会各存一张，文件名后加 `-1`、`-2`；只有一个显示器时不加后缀。指定 `-Monitor <n>` 时只存该显示器。`-Out` 默认为 `%TEMP%\wp-<时间戳>.png`。

推荐流程：先执行一次 `install`，此后使用 `unlock`。

`fastunlock` 首次调用时先完成安装再解锁，比先 `install` 再 `unlock` 少一次调用。UAC 为默认设置时，安装需要确认，锁屏状态下无法完成。

## 示例

```
windows-permissions.cmd status -Quiet
windows-permissions.cmd unlock -TimeoutSec 30
windows-permissions.cmd shot -Monitor 1 -Out C:\tmp\a.png
windows-permissions.cmd shot -Process msedge -TitleLike DeepSeek -Out C:\tmp\b.png
```

## 错误码

失败时命令以 1 退出。`pin:`、`secret:` 开头的标记写进 `scripts\unlock.log`；`FAILED: still locked`、`no matching window` 直接打在 stdout。

| 标记 | 含义 | 处理 |
|---|---|---|
| `pin: nothing recognisable` | 既没有密码框也没有登录选项 | 用 `status` 确认仍在锁屏；若仍在锁屏，手动退回首页 |
| `pin: no PIN option` | 登录选项里没有 PIN | 先手动打开登录选项，确认可用的登录方式；只有密码时用 `secret` 写入密码 |
| `pin: no password field` | 点了 PIN，密码框未出现 | 不要重试，先手动确认当前停留在哪一页 |
| `secret: checksum mismatch` | 凭据文件损坏，或来自另一台机器 | 重新执行一次 `secret <PIN>` |
| `FAILED: still locked` | 等待超时仍处于锁定 | 查看日志最后一行的终止原因；若连 `spawn start` 都没有，说明提权或任务未执行 |
| `no matching window` | 指定进程没有可见窗口 | 核对进程名，或改走整屏 |

这三种失败都不会输入 PIN。其中 `pin: no PIN option` 和 `pin: no password field` 在报错前已经点过登录选项或 PIN 项，界面状态已经改变，重试前先确认当前停在哪一页。

## 状态矩阵

| 状态 | unlock | shot |
|---|---|---|
| 已锁定 | 已装任务 1.4s，未装约 5s | 可用 |
| 已解锁 | 无需调用 | 可用 |
| S0 待机 | 不可用 | 不可用 |
| 休眠 / 关机 | 不可用 | 不可用 |

实现原理、编译、日志和回归测试见 `TECHNICAL.md`。
