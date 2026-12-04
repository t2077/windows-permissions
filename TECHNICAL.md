# 技术说明

## 1. 组件

```
windows-permissions.cmd / .ps1   入口
      ├─ unlock.exe              C++ 核心
      ├─ capture-window.ps1      窗口截图
      ├─ trigger.ps1             提权 + 一次性 SYSTEM 任务
      └─ secret.bin              加密凭据
```

`unlock.exe` 的模式：`status` 只读诊断 / `spawn` 起子进程 / `stage1` 收布幕（Default 桌面）/
`pin` 定位并输入（Winlogon 桌面）/ `setsecret` 写凭据 / `uia` 导出界面树。

## 2. 为什么是两个进程

- 输入按桌面隔离，不是按权限
- 布幕在 `WinSta0\Default`，凭据界面在 `WinSta0\Winlogon`
- `SendInput` 只投递到调用线程所在桌面；从 `Default` 用 `SetThreadDesktop` 切到 `Winlogon` 再发键，返回 `ERROR_ACCESS_DENIED (5)`
- 可行的做法只有**创建时**用 `lpDesktop` 指定桌面

```
spawn (SYSTEM, session 0)
 ├─ stage1  winsta0\Default   → 发一个 a
 └─ pin     winsta0\Winlogon  → 定位 + 输入
```

`spawn` 不等 `stage1` 退出，`pin` 自己轮询等页面。

## 3. 定位逻辑

- 不按 Tab：首页会变，同一个 Tab 序号在不同页面会指到不同控件

1. 找 `IsPassword=1` 的元素 → `SetFocus` 后输入
2. 没有就 `Invoke` `SignInOptionsLink`
3. 再 `Invoke` `SignInOptionsItem_{D6886603-9D2F-4EB2-B667-1971041FA96B}`（PIN 的固定 GUID）
4. 都找不到 → 一个键都不发，写日志退出

## 4. UIA 读取

- 入口必须是窗口句柄。从桌面根节点 `FindAll(Descendants, TrueCondition)` 只有 2 个节点，是截断的假象；`ElementFromHandle` + `TreeScope_Subtree` 才是 19–23 个。
- `FindWindow(L"LogonUI LogonWindow")` 拿不到，句柄实际来自 `GetForegroundWindow()`。
- 空参数会被当成缺参数，该省略而不是传空串。

## 5. 时序

- 全部轮询，没有固定 `Sleep`
- 页面就绪：`pwd=1` 或 `SignInOptionsLink` 出现
- 选项展开：GUID 项出现
- 密码框：`pwd=1` 出现
- 焦点：`get_CurrentHasKeyboardFocus` 为真
- 实测 360–700ms，波动来自 Windows 渲染页面

## 6. 截图

| | 整屏 | 单窗口 |
|---|---|---|
| API | `CopyFromScreen` | `PrintWindow(hwnd, hdc, 2)` |
| 锁屏时 | 抓锁屏画面 | 抓窗口原本内容 |
| 依赖 | 桌面可见 | 有 HWND 即可 |

- `PrintWindow` 的 flag 必须是 `2`（`PW_RENDERFULLCONTENT`），否则 Chromium/Electron 窗口是黑的
- 整屏前必须 `SetProcessDPIAware()`，否则拿到缩放后的逻辑尺寸
- 默认每块显示器各存一张（`-1.png`、`-2.png` 后缀），`-Monitor N` 只抓一块
- 窗口截图用同目录的 `capture-window.ps1`，原样取自 `screenshot` 技能，逻辑不另写一份

## 7. 凭据存储

- SYSTEM 读凭据，DPAPI 不可用：用户范围解不开，机器范围谁都能解

```
密钥 = SHA-256(MachineGuid + "windows-permissions/v1")
文件 = "WPS1" | nonce(12B) | sum(4B) | ChaCha20(pin)
```

- SHA-256 走 CNG，nonce 每次随机
- 机器绑定：拷贝到别处解不开，重装后要重设
- 性质是混淆不是保密，能同时读到 `unlock.exe` 和 `MachineGuid` 的人可以还原
- 它解决的问题只是磁盘上不出现明文

## 8. 权限

- `lock` 不需要管理员
- `unlock` 需要 SYSTEM，因为安全桌面 DACL 只给 SYSTEM
- 获取方式：注册 `-UserId SYSTEM` 的计划任务，由 Task Scheduler 创建进程，不从管理员令牌转换
- 提权靠 `Start-Process -Verb RunAs`，默认每次解锁都走一次，约 1.3 秒
- 可选快路径：`install` 注册一个无触发器的 SYSTEM 任务并把 ACL 放开给已认证用户，之后 `unlock` 只用 `schtasks /run` 启动它，不再提权（1.4 秒 vs 5 秒）
- 默认 UAC 会弹确认框，而弹框出现在安全登录界面上，无人值守时没有人能点
- 正确做法是执行一次 `install`，之后走 `schtasks /run` 不再提权，UAC 保持默认
- 不要为此把 `ConsentPromptBehaviorAdmin` 调成 0，那会把全机的提权确认一并关掉

## 9. 编译

```
g++ -O2 -static -municode -o unlock.exe unlock.cpp ^
    -lwtsapi32 -ladvapi32 -luser32 -lole32 -loleaut32 -luuid -lbcrypt
```

MinGW-w64，约 1.27 MB，无外部 DLL。改了源码必须重编，否则跑的是旧二进制。

## 10. 日志

`scripts\unlock.log` 追加写，每行 `[时:分:秒.毫秒][PID] 内容`。成功一次的样子：

```
spawn start
launch stage1 on winsta0\Default pid=...
launch pin on winsta0\Winlogon pid=...
stage1 inputDefault=1
stage1 switched=1
pin: t=140ms pw=... link=0
pin: field ready at t=140ms
pin: typed=1 len=6 total=250ms
```

`stage1 inputDefault=0` 不是错误，说明触发时布幕已收起。终止行的含义见 `SKILL.md`。

## 11. 调参与回归

- 换凭据：`windows-permissions.cmd secret <PIN>`，不要手改 `secret.bin`
- 看过程：`scripts\delay.txt` 写 `900`，每步停 900ms；删掉恢复全速
- 回归四条：`status` / `lock` / `unlock` / `shot -Out ...`
- `shot` 必须打开看内容，只看分辨率和文件大小判断不了对错

## 12. 清理

`trigger.ps1` 自己删任务。异常中断可能留下 `_WinUnlock`：

```
schtasks /delete /tn _WinUnlock /f      # 需要管理员
```
