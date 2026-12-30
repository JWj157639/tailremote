# 远程批注（Remote Annotation）方案设计

> 状态：设计稿，待评审；本文不改代码。
> 范围：**仅 Windows 主机**；**控制端（浏览器 viewer）在被控端桌面实时批注**；典型场景为 1 对 1 会话。

---

## 0. 大白话版：这个功能怎么用

把两台电脑叫做 **A** 和 **B**：

- **A**：你在浏览器里操作远程桌面的那台电脑（主控端）。
- **B**：被你远程控制的那台 Windows 电脑（被控端），笔迹要画在 B 的真实桌面上。

使用流程：

1. A 在浏览器工具栏点「批注」按钮 → 向 B 发出申请。
2. B 的屏幕上弹出一个提示框：「A 申请在桌面上批注」，带 **60 秒倒计时**和「同意 / 拒绝」两个按钮。**没点就是拒绝**（超时、关掉窗口、断开连接都算拒绝）。
3. B 点了「同意」之后，A 才能开始画；A 用**画笔、荧光笔、箭头**在远程画面上涂画，B 的真实桌面上会同步出现这些笔迹。
4. 画画的时候不会误点 B 的鼠标、也不会打出文字；A 点「退出批注」就恢复操作。B 随时可以按「结束批注」收回权限。
5. 断开连接后，B 桌面上的笔迹自动擦掉，权限自动失效；下次要重新申请。

---

## 1. 目标与边界

### 目标
- A 在浏览器里用画笔 / 荧光笔 / 箭头做标注，笔迹**实时出现在 B 的 Windows 物理桌面上**，B 本地用户能直接看到。
- **默认不允许批注**：必须由 B 本地用户点击「同意」授权，60 秒内未操作默认拒绝；授权只对本次连接有效，B 可随时收回。
- 批注不干扰正常鼠标 / 键盘控制：开启批注模式后，画布接管指针事件，不再向 B 注入输入。
- 支持撤销上一笔、清空、颜色与粗细选择；断开 / 切换显示器 / 重连后自动清理，不留残影。
- 复用现有认证与 WebRTC 可靠数据通道，不引入任何中转服务器或新 HTTP 服务。

### 非目标（本期不做）
- macOS / Linux 主机端（协议预留扩展空间，但 Windows 之外不改代码）。
- 多控制端同时批注、批注持久化 / 离线留言、截图导出、文字批注框。
- 在安全桌面（UAC / 锁屏）上显示批注：Windows 普通用户会话窗口无法覆盖 `Winlogon` 安全桌面，属平台限制（见 §6.4）。

---

## 2. 现状与关键约束

| 现状 | 对设计的影响 |
|---|---|
| `web/session.js:286-289` 创建两条 DataChannel：`input`（可靠有序）与 `mouse`（`ordered:false, maxRetransmits:0`） | 批注走可靠有序的 `input` 通道；笔迹顺序天然有保证，无需额外序号纠错；不改 `tailrtc/` |
| `tailrtc/src/sctp_data.c:271-327` 按 payload 首字节分发，丢弃 stream id / ppid；`tailrtc_transport.c:209-231` 回调 `on_datachannel_message(user_data, data, len)` | 主机不能按 channel label 区分消息，必须用**独立的操作码段**区分批注与输入 |
| `web/input-sender.js:1-16` 与三端主机：viewer→host 使用 `0x01..0x09`，host→viewer 使用 `0x10..0x16` | 新增 viewer→host `0x0A..0x0E`（授权申请 + 笔迹）；新增 host→viewer `0x17`（授权结果 / 状态）；互不冲突 |
| `web/input-sender.js:120` `toU16` 将坐标归一化到 `0..65535`；`web/input.js:319-330` `pointAt` 基于 `zoom.frame` 计算归一化坐标；Windows `windows/host/rtc/Input.cpp:112-119` `normCoord` 用 `display_.bounds` 反算屏幕坐标 | 批注沿用同一套归一化坐标系，**与视频像素、鼠标注入完全对齐**；DPI / 缩放 / 平移 / 多显示器都不需要额外换算 |
| `windows/host/rtc/Session.cpp:162-205` `onDataChannelMessageCb` 在 TailRTC IO 线程执行；`0x01..0x09` 进 `input_.receiveBinary` | 批注帧必须在此处拦截，**不得**进入 `Input::receiveBinary`；窗口绘制不能发生在 IO 线程 |
| `windows/host/HostSessionRoutes.cpp:137-300`：`POST /api/offer` 每 `clientId` 最多 8 会话，新 `clientId` 会顶掉其他 `clientId` 并发 `"session-replaced"`；`web/session.js:199-210` `BroadcastChannel` 保证同浏览器单 tab 控制 | 实际是 1 对 1 控制关系；批注所有权绑定到当前活动 `tv::Session`，会话失效即清空 |
| Windows 目前没有通用桌面 overlay；`Main.cpp:590` 仅在桌面交互模式有 `GetMessageW` 循环，服务模式（`--host`）没有 GUI 消息循环 | 批注窗口应由**独立的懒启动 UI 线程**承载，不能依赖 `Main.cpp` 的窗口消息循环 |
| Windows 视频采集同时使用 WGC（`GraphicsCapture.h`）和 GDI 回退（`DesktopGdi.cpp`） | 用 `WDA_EXCLUDEFROMCAPTURE` 在 DWM 合成层摘除批注窗口，避免视频回传产生重影（§5.4） |

---

## 3. 总体架构

```text
┌─ 浏览器控制端 (web/) ──────────────────────────────────────────┐
│ toolbar[#annotateButton] → annotation.js                       │
│  ├─ 先发「申请批注」，等 B 同意后才出现工具条与画布             │
│  ├─ <canvas> 覆盖 zoom.frame，本地即时预览                     │
│  ├─ pointer 事件拦截（阻止 input.js / mobile-ui.js 收到）      │
│  └─ annotation-protocol.js 编码二进制帧                        │
└──────────────────────┬─────────────────────────────────────────┘
                       │ WebRTC DataChannel 'input' (可靠有序)
                       ▼
┌─ Windows 主机 (windows/host/) ─────────────────────────────────┐
│ Session::onDataChannelMessageCb  (TailRTC IO 线程)             │
│  ├─ 0x0A..0x0E → annotation::Protocol::decode(校验/限流)      │
│  └─ AnnotationController::post(ownerSession, frame)           │
│        │ PostMessageW / 线程安全队列                           │
│        ▼                                                       │
│ 独立批注 UI 线程 (懒启动)                                       │
│  ├─ PermissionPrompt: 60s 弹窗「同意/拒绝」，默认拒绝          │
│  │  同意 → 0x17 回 A；拒绝/超时 → 0x17 回 A 并忽略笔迹帧      │
│  ├─ 同意后显示「远端正在批注 / 结束批注」状态条                │
│  └─ AnnotationOverlay: WS_EX_LAYERED|TRANSPARENT|TOPMOST 窗口  │
│     + 32bpp DIB 画布 + UpdateLayeredWindow(Indirect)           │
│     + WDA_EXCLUDEFROMCAPTURE                                   │
└────────────────────────────────────────────────────────────────┘
```

核心原则：
1. **协议层纯函数化**：编解码与状态校验不依赖 Win32，便于在 Windows C++ 单测与 Node.js 单测中用同一组 golden vector 验证。
2. **IO 线程只做解码与入队**，所有 Win32 窗口创建、GDI 绘制、窗口销毁都在批注 UI 线程执行。
3. **懒创建**：不启用批注的普通会话零窗口开销、零额外线程。

---

## 4. 线协议设计

### 4.1 操作码分配

| 方向 | 操作码 | 用途 |
|---|---|---|
| viewer → host | `0x01..0x09` | 现有输入（鼠标 / 键盘 / 滚轮 / 缩放 / 手写笔） |
| viewer → host | **`0x0A..0x0E`** | **新增批注（授权申请 + 笔迹）** |
| host → viewer | `0x10..0x16` | 现有光标 / 剪贴板 / SAS / 更新状态 |
| host → viewer | **`0x17`** | **新增批注授权结果与状态通知** |
| host → viewer | `0x18..0x1F` | 预留 |

`Session::onDataChannelMessageCb` 的分支顺序改为：先判 `0x0A..0x0E` → `onAnnotationFrame`，再判 `0x01..0x09` → `input_.receiveBinary`，最后文本命令。macOS / Linux 忽略 `0x0A..0x0E`（它们现有 fast path 只匹配 `0x01..0x09`，其余走文本命令解析并自然丢弃），因此不会破坏三端兼容性。

### 4.2 帧格式（小端，复用可靠 `input` 通道）

| Op | 方向 | 名称 | 布局 | 说明 |
|---|---|---|---|---|
| `0x0E` | A→B | `ANNOT_REQUEST` | `tag(1)` = 1 B | A 点「批注」后发送，申请授权；同一会话同一时刻只允许一个待处理申请 |
| `0x0A` | A→B | `ANNOT_BEGIN` | `tag(1) strokeId(u16) tool(u8) colorIdx(u8) width(u16) x(u16) y(u16)` = 11 B | 仅授权后有效。`tool`: 0=画笔, 1=荧光笔, 2=箭头；`colorIdx` 为调色板索引 0..7；`width` 为以 1080p 显示高度为基准的逻辑像素 1..64，主机按 `bounds` 高度等比缩放并 clamp |
| `0x0B` | A→B | `ANNOT_POINTS` | `tag(1) strokeId(u16) count(u8) [x(u16) y(u16)]*count` = 4+4·count B | 批量追加点，`count ∈ 1..60`（单帧 ≤ 244 B，远小于 SCTP MTU 1200） |
| `0x0C` | A→B | `ANNOT_END` | `tag(1) strokeId(u16)` = 3 B | 结束当前笔；箭头工具据此画箭头头部 |
| `0x0D` | A→B | `ANNOT_CONTROL` | `tag(1) action(u8)` = 2 B | 0=撤销最后一笔, 1=清空全部, 2=退出批注（A 主动结束并释放授权） |
| `0x17` | B→A | `ANNOT_STATUS` | `tag(1) code(u8) detail(u8)` = 3 B | `code`: 0=同意, 1=拒绝, 2=超时(默认拒绝), 3=B 端收回权限, 4=采集回退提示(见 §5.4)；`detail` 预留 |

坐标 `x/y` 与鼠标输入一致：相对于当前会话 `display_.bounds` 的 `0..65535` 归一化值；`web/annotation.js` 用与 `input.js:pointAt` 相同的 `zoom.frame` 映射计算。

`strokeId` 由控制端每笔单调递增（u16 循环）；由于通道可靠有序，主机只需校验 `POINTS` / `END` 的 `strokeId` 与当前活跃笔一致即可丢弃错配帧，不需要复杂的重排缓冲。

### 4.3 校验与资源上限

- 严格长度校验；未知操作码、越界 `colorIdx` / `tool` / `width` / `count` / 非有限值一律丢弃。
- **授权门禁**：`ANNOT_REQUEST` 之外的 `0x0A..0x0D` 帧，在 `approved_ == true` 之前**全部静默丢弃**，A 在收到 `0x17 code=0` 之前也不允许发送笔迹帧；避免 B 还没点同意就被画。
- 重复申请：已有待处理申请或已授权时忽略新的 `ANNOT_REQUEST`；B 拒绝 / 超时后，A 至少间隔 2 秒才能重新申请，防止弹窗轰炸。
- 主机状态上限：最多 256 笔、单笔 4096 点、总计 16384 点（约 64 KB 坐标内存）；触顶后忽略新点并停止接收当前笔，防止恶意占内存。
- 控制端按 `requestAnimationFrame` 合并指针点（约 60 Hz），每帧最多 60 点；超过则拆分多帧。
- 不传输原始 RGBA 位图，避免大包与 SCTP 分片拥塞视频通道。

### 4.4 可选扩展（本期不实现）
- `0x18..0x1F` host→viewer 扩展：按笔确认 ack / 能力声明等。

---

## 5. Windows 主机侧设计

### 5.1 模块划分

新增目录 `windows/host/annotation/`：

| 文件 | 职责 |
|---|---|
| `Protocol.h` / `Protocol.cpp` | 纯数据 `Frame` 结构 + `decode(bytes,len)` + 合法性校验；不依赖 Win32，供单测直接调用 |
| `AnnotationController.h` / `AnnotationController.cpp` | 进程级单例：授权状态机（待审批 / 已同意 / 已拒绝）、所有权（owner session）、笔迹历史与资源上限、把帧投递到 UI 线程、会话结束清理 |
| `PermissionPrompt.h` / `PermissionPrompt.cpp` | B 桌面上的 60 秒授权弹窗与同意后的「结束批注」状态条；带明确 TailRemote 标识，避免被误认为系统弹窗 |
| `AnnotationOverlay.h` / `AnnotationOverlay.cpp` | Win32 分层窗口 + DIB 绘制；仅在 UI 线程调用 |

接入点：
- `windows/host/rtc/Session.h` / `Session.cpp`：在 `onDataChannelMessageCb` 分发 `0x0A..0x0E` 到 `annotation::controller().onFrame(this, data, len)`；通过 `Session::sendBinary` 发送 `0x17` 授权结果；在 `closeSession()` / `~Session()` 调用 `annotation::controller().releaseSession(this)`；在 `switchDisplay()` / `displayChanged()` 调用 `clearForDisplayChange()`。
- `windows/CMakeLists.txt`：`rtc` 或 `host` 静态库加入上述源文件；批注 UI 线程链接 `user32` / `gdi32`（已在 `rtc` 的链接列表中）。

### 5.2 所有权与生命周期（1 对 1）

- `AnnotationController` 持有 `void* ownerSession_`（当前 `tv::Session*`）、`enum State { Idle, Pending, Approved }` 与 `std::mutex`。
- 收到 `ANNOT_REQUEST` 时：若 `Idle` → 置 `Pending`，把 `this` 记为 owner，投递「弹窗」消息到 UI 线程，启动 60 秒计时；若 `Pending` / `Approved` → 忽略。
- 60 秒内 B 点「同意」→ 置 `Approved`，通过 owner 的 `Session::sendBinary` 发 `0x17 code=0`，弹出「远端正在批注 / 结束批注」状态条，此后接受该 owner 的 `0x0A..0x0D`。
- B 点「拒绝」、60 秒超时、关闭弹窗或会话断开 → 发 `0x17 code=1/2`（会话已断则无需发），回到 `Idle` 并释放所有权；**默认拒绝**。
- B 点状态条「结束批注」→ 发 `0x17 code=3`，清空笔迹、关闭分层窗口、回到 `Idle`；A 收到后自动退出批注模式。
- 会话关闭（`closeSession` / `onDisconnectedCb` / `DELETE /api/sessions/:id` / `"session-replaced"` 导致析构）时：若 owner 匹配，撤销授权、取消弹窗计时、清空笔迹、销毁分层窗口、释放所有权。
- 切换显示器（`Session::switchDisplay`）或捕获边界（`display_.bounds` 更新）变化时清空笔迹并重建窗口几何，避免笔迹错位（授权保留）。
- 触发 SAS（`"sas"` 分支）前清空批注并撤销授权，因为安全桌面上批注层不可见且随之切换用户会话。

### 5.3 UI 线程与窗口实现

- **独立 UI 线程**：`AnnotationController` 懒启动一个 `std::thread`，注册窗口类 `TailRemote.AnnotationOverlay`，创建隐藏消息-only 窗口或创建分层窗口本身，运行 `GetMessageW` 循环；所有绘制请求通过 `PostMessageW(hwnd, kAnnotFrameMsg, ...)` 投递（帧结构体堆分配，`lParam` 传指针，WndProc 负责 `delete`），IO 线程不阻塞。
- **窗口属性**：
  ```text
  exStyle = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE |
            WS_EX_TOOLWINDOW | WS_EX_TOPMOST
  style   = WS_POPUP
  ```
  位置/尺寸取虚拟桌面 `SM_XVIRTUALSCREEN / SM_YVIRTUALSCREEN / SM_CXVIRTUALSCREEN / SM_CYVIRTUALSCREEN`（或当前 `display_.bounds`；虚拟桌面可覆盖跨屏批注）。`ShowWindow(SW_SHOWNOACTIVATE)` + `SetWindowPos(HWND_TOPMOST, ..., SWP_NOACTIVATE)`，保证不抢焦点、不吃鼠标。
- **绘制表面**：32bpp 自上而下 DIB section (`CreateDIBSection` + `CreateCompatibleDC`)，透明背景，预乘 alpha BGRA，通过 `UpdateLayeredWindow` (`blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA}`) 刷新；撤销/清空时全量重绘，追加点时只用 `UpdateLayeredWindowIndirect` 的 `rcDirty` 刷新脏矩形，避免 4K 整屏每帧重绘。
- **绘制算法**：
  - 画笔：中点二次贝塞尔平滑 + `ExtCreatePen(PS_GEOMETRIC | PS_ENDCAP_ROUND | PS_JOIN_ROUND, ...)` 抗锯齿折线。
  - 荧光笔：较粗、alpha ≈ 0.35（预乘）的圆头折线，重叠处用 `R2_MASKPEN` 或单笔一次性 path 避免叠加深色结节。
  - 箭头：`ANNOT_END` 时按最后两点方向画两条箭头边。
- **坐标映射**：归一化 `u16 → display_.bounds` 内像素（与 `Input::normCoord` 的前半段一致），再减去虚拟桌面原点得到窗口局部坐标。

### 5.4 双重绘制与回传视频（已核实）

批注窗口画在 B 桌面上，默认会被 WGC / GDI 采集进视频流并回传给 A；若 A 同时画本地预览，就会出现「本地即时笔迹 + 视频延迟笔迹」双影。

**已核实的机制与结论**：
- `SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE)` 在 **DWM 合成层**把窗口只送进物理显示器管道、不送进任何采集管道，因此 **WGC 与 GDI 整屏 `BitBlt`（`GetDC(NULL)`）两条路径都有效**：被排除窗口的位置在采集图里透出下层桌面/背景，而不是笔迹或黑块。
- 与透明分层窗口（`WS_EX_LAYERED` + `UpdateLayeredWindow`）**正交不冲突**：前者管「怎么画」，后者管「合成时送哪条管道」。
- 最低干净生效版本：**Windows 10 2004（build 19041）及以上**；Windows 11 全系一致。build < 19041 时该标志退化为 `WDA_MONITOR`，采集里变成黑块（观感比双影更差），必须走降级路线。
- 这是 best-effort 显示行为而非安全特性（微软明确声明），用于自家防重影完全够用。TailRemote 抓的是整屏而非单窗口，`PrintWindow` 的黑块行为与本方案无关。

**实现约定**：
1. 版本判断复用 `windows/host/cli/CliStatus.cpp:43-56` 的 `RtlGetVersion` 方式读 `dwBuildNumber`，`>= 19041` 才启用 `WDA_EXCLUDEFROMCAPTURE`（不依赖清单版本的 `IsWindowsVersionOrGreater`）。
2. 创建批注窗口后调用 `SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE)`；**窗口显示状态或样式变化后补设一次**（规避个别 Windows 版本 hide/show 后「读回值正确但实际出黑块」的已知怪状态），不单靠 `GetWindowDisplayAffinity` 读回值判断成功。
3. 若 build < 19041 或 `SetWindowDisplayAffinity` 失败：主机给 A 发 `0x17 code=4`，A 隐藏本地预览画布，改为「只看视频回显」（有网络 RTT 延迟，但无双影、无黑块）。
4. 真机验收时仍按 §6.4 第 5 条核对 WGC 与 GDI 两条采集路径均无重影/黑块。

### 5.5 B 端授权弹窗（权限核心）

- **弹窗位置与形态**：由批注 UI 线程在 B 的交互桌面创建独立 Win32 对话框（置顶、可交互、带 TailRemote 图标与明确文案），不依赖控制面板是否打开。文案示例：「远程批注请求 / 对方申请在自己的桌面上画线 / 60 秒内未选择将自动拒绝」，按钮「同意」「拒绝」，右上角显示倒计时。
- **弹窗安全细节**：
  - 弹窗本身**不能被批注层遮挡**（审批通过前不会创建批注层）。
  - 弹窗必须明显区别于 Windows UAC / 系统对话框，避免被用作钓鱼诱导；显示 TailRemote 名称与请求方标识（如 Tailnet 设备名或 IP）。
  - 窗口关闭、最小化后不可见、会话断开、60 秒倒计时归零，均视为**拒绝**。
  - 同一时刻只弹一个申请，重复申请在主机侧忽略，A 侧 2 秒内不可重试。
- **同意后的常驻状态条**：弹窗切换为紧凑状态条「远端正在批注」+「结束批注」按钮，让 B 始终知道桌面上有远端笔迹，并可随时一键收回授权；收回时发 `0x17 code=3`，A 立即退出批注模式。
- **认证复用**：申请帧与输入帧走同一条已鉴权通道，不新增 HTTP 接口。
- **文案语言**：v1 弹窗与状态条使用英文文案（与主机现有少量硬编码英文提示一致，如 `SetupError.h`）；多语言可后续接入 `windows/host/I18n.h` 的键表与 8 个语言包。
- **服务模式限制**：若 TailRemote 以 Windows 服务（Session 0）运行，无法在交互桌面弹窗；此时申请直接按超时拒绝并给 A 提示「对方桌面无法弹出授权提示」。当前 `--host` 由交互会话启动，符合弹窗前提（见 §7 第 4 条）。

---

## 6. 浏览器控制端设计

### 6.1 新增文件与接入点

| 文件 | 职责 |
|---|---|
| `web/annotation-protocol.js` | 编码 `ANNOT_REQUEST / BEGIN / POINTS / END / CONTROL`、解码 `ANNOT_STATUS`，与主机 `Protocol.cpp` 共用常量与 golden vector |
| `web/annotation.js` | `installAnnotation({ stage, zoom, toolbar, send, getSession, ... })`：工具栏开关、工具条 UI、画布、事件拦截、本地预览、生命周期清理 |
| `web/style.css` | 批注画布、工具条、按钮样式（暗色主题一致） |
| `web/index.html` | `#annotateButton` 加入 `#toolbar`；`#annotateCanvas` 加入 `#stage`；`<link rel="modulepreload" href="/annotation.js" />` |
| `web/app.js` | 在 `installInput` 之后调用 `installAnnotation`；`send: (bytes) => getCurrent()?.sendAnnotation(bytes) ?? false`；会话变更时 `annotation.reset()` |
| `web/session.js` | `session` 增加 `sendAnnotation(bytes)`（扩展 `sendRaw` 或新增 `sendBinary`，写可靠 `input` 通道）；`stopSession / retire / directionSwitched` 时回调 `annotation.reset()` |
| `web/i18n.js` + `web/i18n/*.json`（8 个外部语言包） | 新增 `annotate.*` 文案，并更新 `I18N_VERSION` 哈希（`scripts/minify-web.py` 会校验） |

`scripts/minify-web.py:580-595` 以 `app.js` 为入口用 esbuild 自动打包，新模块只要从 `app.js` 导入就会被打包；`index.html` 的 `modulepreload` 会在打包时自动剔除已合并的条目，无需改脚本。

### 6.2 画布对齐与坐标

- `#annotateCanvas` 为 `#stage` 的子元素，`position:absolute; pointer-events:auto`，按 `zoom.frame` 的 `left/top/width/height`（相对 stage）定位，DPR 适配；在 `ResizeObserver`、`video.resize`、`window.resize` 以及批注模式激活期间每帧同步位置。
- 指针归一化复用 `web/input.js:319-330` 的公式：`x = clamp((clientX - frame.left) / max(1, frame.width - 1))`，`y` 同理；然后 `toU16` 得到 `0..65535`。因此缩放（1× / 2× / actual pixels）、拖动、触屏手势下坐标都与主机一致。
- 开启批注模式时在 `#stage` 捕获阶段拦截指针事件（`stopPropagation()` + `preventDefault()`），使 `input.js:373+`、`input-touch.js`、`app.js:582` 的 toolbar 折叠逻辑不会把批注动作当成远程输入；`setPointerCapture` 保证拖出画面仍能连续绘制并 clamp 坐标。
- 键盘快捷键（如 `[` `]` 调粗细、`Ctrl+Z` 撤销、`Esc` 退出批注模式）只在批注模式激活时处理，避免影响 `input.js` 的远程键盘发送。

### 6.3 工具与交互

- 工具栏按钮 `#annotateButton` 点击后进入「等待对方同意」状态（按钮显示等待中 / 倒计时，期间不能发送笔迹）；收到 `0x17 code=0` 才激活批注模式（`aria-pressed`），展开紧凑工具条：**画笔 / 荧光笔 / 箭头**、8 色调色板、粗细、撤销、清空、退出。
- 收到 `0x17 code=1/2`（拒绝 / 超时）时弹出短提示「对方拒绝了批注请求」，按钮恢复可用，2 秒后可重新申请；收到 `code=3`（B 端收回权限）时立即退出批注模式并提示「对方已结束批注」。
- 本地预览默认开启（build ≥ 19041 且 `WDA_EXCLUDEFROMCAPTURE` 生效）；若收到 `0x17 code=4`（老系统或排斥设置失败）则隐藏本地预览，改用视频回显，避免重影或黑块。
- 会话断开、重连、`session-locked`、`direction-switched`、切换显示器时清空画布并重置授权与工具状态，避免旧笔迹叠加到新会话。

### 6.4 测试

- `tests/annotation.test.mjs`（Node `node:test`）：帧编码 golden vector、批量点拆分、坐标 clamp、笔 id 递增、控制帧。
- `windows/tests/test_annotation_protocol.cpp`：与 JS 共享同一组 golden vector 的解码测试、异常长度 / 越界枚举 / 上限测试；加入 `windows/CMakeLists.txt` 的 `TAILREMOTE_BUILD_TESTS`。
- `windows/tests/test_annotation_controller.cpp`（可选）：用假帧投递验证所有权转移、会话释放清理、显示切换清理。
- CI：`.github/workflows/build-windows.yml` 已覆盖 `windows/**` 与 `web/**`；`.github/workflows/ci-checks.yml` 已通过 `tests/*.test.mjs` 覆盖新增 JS 单测，无需修改路径过滤；`web` 改动会同时触发 web-checks 与 build-windows。
- 手工验收清单（Windows 10/11 真机）：
  1. A 点「批注」后 B 弹出 60 秒授权框；点「拒绝」或等 60 秒超时，A 收到拒绝提示且 B 桌面上无任何笔迹；
  2. B 点「同意」后 A 才能画，笔迹出现在 B 物理桌面，且鼠标 / 键盘能穿透批注层操作下方应用；
  3. B 点「结束批注」后 A 立即退出批注模式，B 桌面笔迹清空；
  4. 授权弹窗与状态条不抢应用焦点、不出现在 Alt+Tab / 任务栏；
  5. WGC 与 GDI 两种采集路径下，视频回传无双影（验证 display affinity 或回退策略 B）；
  6. 断线 / 重连 / 切换显示器 / 会话被顶掉后授权失效且无残影；
  7. UAC / 锁屏时无法授权（默认拒绝），批注不可见且不报错；
  8. 多屏与 HiDPI 缩放下笔迹与指针位置对齐。

---

## 7. 已知平台限制（需明确告知）

1. **安全桌面 / UAC / 锁屏**：普通用户会话的分层窗口无法覆盖 `Winlogon` 安全桌面， SAS 触发时会清空批注。
2. **提权进程**：以普通完整性级别运行的主机进程，其分层窗口无法显示在高完整性（管理员 / 提权）窗口之上；除非 TailRemote 主机本身以管理员或服务 SYSTEM 会话运行（另需评估安全性）。这与 Windows 的 UIPI 限制一致。
3. **全屏独占应用 / 某些游戏**：DirectX 独占全屏或强制置顶窗口可能遮挡批注层；WGC 采集路径下表现需在真机确认。
4. **跨会话控制台**：Windows 服务模式下如果会话 0 与交互桌面隔离，批注窗口必须在交互用户会话内创建；当前 `--host` 由交互会话启动，符合此前提，实现时应校验窗口所属 session ID。

---

## 8. 分阶段实施建议

| 阶段 | 内容 | 产出 |
|---|---|---|
| P1 | `annotation-protocol.js` + `Protocol.cpp` + 双端单测 | 冻结线协议，确保两端一致 |
| P2 | Windows `AnnotationController`（含 60s 授权状态机）+ `PermissionPrompt` + `AnnotationOverlay` + `Session` 接入 | B 端授权弹窗、同意后桌面可见且点击穿透、生命周期正确 |
| P3 | `web/annotation.js` + 工具栏 / i18n / 本地预览 + `session.js` 接入 | A 端申请、等授权、画笔 / 荧光笔 / 箭头、撤销 / 清空 |
| P4 | build < 19041 回退分支 + 手工验收清单（§6.4） | 可发布 |

---

## 9. 已敲定的实现细节

- 范围：仅 Windows 主机；1 对 1；A 申请 → B 在 60 秒内同意/拒绝，默认拒绝；B 可随时收回权限。
- 首版工具：画笔 / 荧光笔 / 箭头（含颜色、粗细、撤销、清空）。
- 采集排斥：`WDA_EXCLUDEFROMCAPTURE` 对 WGC 与 GDI 整屏 `BitBlt` 均有效，且与分层窗口正交；按 `RtlGetVersion` 的 build 号 `>= 19041` 启用，显示/样式变化后补设一次；build < 19041 或调用失败时用 `0x17 code=4` 让 A 切到「只看视频回显」。
- 真机验收：确认 WGC 与 GDI 两条路径无重影/黑块；确认 UAC/锁屏与提权窗口场景下不报错、不残留（§6.4、§7）。
