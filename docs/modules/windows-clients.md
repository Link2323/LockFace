# Windows 客户端组件

[锁屏组件](../../src/provider/)和[注册控制台](../../src/console/)通过[本地管道](../contracts/ipc.md)访问服务。界面语言和持久化角度标签见[本地化](localization.md)。

## Credential Provider

### 显示与认证

LogonUI 加载 `LockFaceCredentialProvider.dll`，支持登录和解锁。组件仅读取 `users.dat` 公开头部的账户数，无录入时隐藏磁贴。

- `SetSelected` 后才监听输入。普通按键触发一次，壁纸吞掉按下事件时也接受孤立的释放。初始锁屏过滤 Win+L 残留，失败重试先等原先按住的键和按钮释放。Raw Input 注册失败时在凭据视图轮询键盘边沿。
- 鼠标移动不启动认证。点击推走壁纸后，凭据视图内完整按下并释放才产生候选。保留 50 ms 取消窗口，提交前复核选中状态和事件代次。提示只在前台凭据视图连续安静 300 ms 后显示。
- 进入 `Authenticating` 后，连接、写请求和读响应共用 5 秒。`STATUS` 只更新磁贴，终态先发 `AUTH_ACK` 再回调。断流显示提示，失败时允许重试，避免打断密码输入。取消时回收未完成 I/O，迟到事件不得覆盖新轮次。

### 线程与事件生命周期

- `auth_interaction_policy.h` 中的 `TileSession` 在 STA 上维护选中状态、认证状态和事件代次。取消选中使旧事件失效，保留已就绪的交付和失败状态。显式重试必须先选中磁贴，回调重入后再次检查代次。
- Credential 的认证状态、账户字段、密码、序列化缓存、COM 事件接口和线程句柄只由创建它的 STA 访问。输入 watcher 只发布输入边沿；独立认证线程独占 `PipeClient`，同步执行连接、请求及 `ReadResponses`，不再另建管道读取线程。
- 后台只向临界区保护的队列写入值消息，用 `PostMessage` 唤醒 STA，不调用 COM 或等待界面。STA 更新完整状态后再通知外部，回调重入后复核代次。
- 取消选中、`UnAdvise` 或销毁时先关队列、撤销代次，再取消并 join 线程，最后擦除消息和释放事件。等待期间不持锁、不调 COM。停止事件保留到 I/O 回收和线程退出。
- 线程启动前持有 Credential 引用，启动失败或退出时归还。Provider 释放前先停线程。分发和通知持临时引用，回调使用局部接口与文本副本。工厂在 QI 后释放构造引用，实例和服务器锁计数都为零才允许卸载 DLL。
- 成功重枚举时 `UnAdvise` 保留 Ready 凭据。成功消息无论消费、取消或投递失败都清零。

### 凭据打包

1. 解析并保留 SID、UPN、域/用户名和密码；服务传输域是本机名，不是 AD 域。
2. 用存储 SID 经 `LookupAccountSidW` 反查用户域和 SAM 用户名，只接受 `SidTypeUser`。域既非本机名也非 `MicrosoftAccount`/`AzureAD` 时判为 AD；UPN 含 `@` 不能作为 MSA 的充分条件。SID 查询失败时拒绝序列化，不退回 MSA 路径。
3. AD 和无 UPN 的本地账户使用 Negotiate + `KERB_INTERACTIVE_UNLOCK_LOGON`，域/SAM 分字段写入、字符串使用相对偏移，密码先经 `CredProtectW` 保护。Provider 将使用场景传入 Credential：登录为 `KerbInteractiveLogon`，解锁为 `KerbWorkstationUnlockLogon`。
4. MSA 和现有在线账户路径保留 MSV1_0 + `CredPackAuthenticationBufferW(flags=0)`，有 UPN 时仍使用纯 UPN。本地 SAM 关联 MSA（本地域 + UPN）沿用该路径。
5. 缓存成功的序列化字节及认证包，以便 LogonUI 重复请求；原始密码在所有退出路径清零，缓存于失败、结果回报和销毁时清零。

旧 AD 录入可在提交时用 SID 修正域和 SAM，无需改库。固定 SID 测试只验证路由，真实域控、组策略和锁屏登录尚未验证。

### COM 与注册

CLSID：`{C728CF60-ACEC-4680-9E93-43FBE403729C}`。

字面量同时存在于：

- `src/provider/resource.h`
- `src/provider/dllmain.cpp`
- `src/provider/LockFaceProvider.cpp`
- `installer/LockFaceSetup/internal/com.go`
- `scripts/unregister_dev.bat`（开发环境卸载脚本）

修改必须全部同步（前四处由安装器的 `internal/cross_language_consistency_test.go` 校验）。DLL 使用静态 CRT `/MT`，不依赖安装包的五个 ONNX Runtime DLL。

## 注册控制台

`LockFaceConsole.exe` 需要管理员权限。宿主负责会话与采集，[页面](../../web/)负责展示和轮询。注册端不直接读写凭据库。

控制台在管理员私有命名空间内保持会话单实例。注册宿主前限制 WebView2 导航，只允许首次加载内嵌页面，禁止后续顶层导航、子框架和新窗口。动态内容按文本显示。

### 隐私同意门

安装时确认阅读与每用户人脸授权独立。`WebviewHost.cpp` 从 `PRIVACY.txt` 解析版本。首次授权须明确勾选并成功写入 HKCU。版本失配时重新征求同意，旧版授权可直接撤回。

1. 撤回立即使会话和排队回调失效，停止采集及相机，清空密码和未保存样本。`privacy_withdrawal.*` 写入并刷新 `HKCU\SOFTWARE\LockFace\ConsentWithdrawalPending`。
2. 通过已验证服务提交 `WITHDRAW_CONSENT`。服务持久接受后才禁用认证。此前即使本地禁止预览，既有登录仍可能可用。
3. 服务确认删除后清除并刷新同意记录，最后移除待办并再次刷新。任一步失败都不能显示完成。重启自动重提，允许手动重试。待办未清、读取失败或标记异常时，原生入口也要阻止预览、重新同意、采集和保存。完成后重新同意只恢复预览，需重新录入。

### 账号身份

`session_identity.*` 在构造时读取身份快照，账号变化检测与密码验证时重新查询当前会话。身份来源为：

1. `GetUserNameW` 获取 SAM 用户名。
2. `GetUserNameExW(NameUserPrincipal)` 获取 UPN。
3. UPN 不可用时，仅从当前进程令牌的已启用 MSA 身份组解析邮箱，不使用机器级 IdentityStore 缓存。
4. 当前进程令牌的用户 SID 为身份主源；仅在令牌读取失败时才按 UPN/SAM 查询，并拒绝非用户 SID，避免机器名与用户名相同时误取机器 SID。
5. `src/common/account_identity.*` 用该 SID 反查域/SAM；本机、AD、MicrosoftAccount、AzureAD 分别识别。AD UPN 保留供身份使用，不参与 MSA/local 自动修复和变化提示。身份域不明确时不执行密码校验或账户绑定刷新。

检测 MSA ↔ local 变化时必须保留已有脸并正确更新/清除 UPN。人脸录入要求账户具有 Windows 或 MSA 密码。

`BeginAccountQuery` 异步获取同一份账户快照。无撤回待办时，首次查询检查历史机器 SID 和空 MSA UPN，用服务确认的身份修正结果。切页或撤回丢弃旧回调，失败停止操作，销毁前等查询结束。

### 预览与曝光

WebView2 使用 UI STA，DirectShow 复用当前公寓。`EnrollmentWizard` 持有相机、模型和线程。启用自动调节时，`PreviewExposure` 在帧线程启动前准备，停止并 join 后释放。沿用摄像头设置时保留缓存，不写传感器参数。切换模式后在 UI 线程重建正在运行的预览。

### WebView2 边界

- 每 100 ms 查询 `GetPreviewHealth`。首帧允许 5 秒，出画后连续 200 ms 没有新源帧或解码、桥接停滞时提示。非采集状态下连续 1 秒没有新源帧才释放相机。
- 重连在 UI 线程重建同一设备，3 秒内最多发起三次，间隔 200 ms。锁屏、最小化和采集时拒绝重连。锁屏时释放相机，仅在锁屏前正在预览且录入页仍可见时恢复。

`WebviewHost.cpp` 定义 JS 接口。预览缓存由 `m_frameCacheMutex` 保护。切页、取消采集、撤回和重连后，旧回调不能重启摄像头或推进采集。禁用右键菜单和开发者工具。

### 多角度注册

`EnrollmentCapture` 持有采样线程、进度与样本。取消请求不代表线程退出。退出前禁止重复启动、恢复调光或导出样本。重采时丢弃该角度及后续样本。保存时用 `CopyCompletedSamples` 取独立快照，检查维度、有限值和分组完整性，角度内平均并归一化。保存成功后清除样本和活体证明。

活体和采样两个阶段共用 `enrollment_capture_health.h` 的新帧看门狗：连续 5 秒没有新的相机序号便结束本次采集，重复缓存帧不能续期，已有部分样本也不豁免。持续有新画面、等待用户转头时不触发此超时；活体检查自身仍受 8 秒时限约束。这是注册流程的断流保护，与锁屏认证的 5 秒总预算独立。

正面、左转、右转分别做检测、姿态检查、双模型 PAD 和角度内一致性检查。每个角度保存一条 128 维 SFace 模板，整批交给服务一次提交。禁止跨角度平均。一个账户最多三条。

### 密码与保存

- `LogonUserW` 验证密码：本地账户使用本机 SAM；MSA 保留 UPN + 空域的交互式路径；AD 使用 SID 解析得到的域/SAM 和交互式登录。
- 空密码账户不支持录入或人脸解锁。
- 密码通过加密专用 IPC 交给经 SCM PID 和 SYSTEM 令牌验证的服务，由服务使用用户作用域 DPAPI 加密后返回密文，再提交服务写入 V8 `users.dat`。服务不可用时注册和密码更新失败；不回退到注册进程或机器作用域加密。
- `ENROLLMENT_V1` 按客户端令牌 SID 授权，管理查询只返回本人元数据。只有服务确认后才显示完成。连接忙或不存在时可在 5 秒内重连并复核身份。发送后丢失响应视为结果未知，不自动重放写请求。
- 设置页读取配置失败后禁止提交旧快照。摄像头枚举或解析失败时仍保留已配置的设备选项。禁用的学习参数按读取值保存，恢复界面默认值不会修改它们。
- UI 线程写配置并处理相机重启，后台只等待 `CONFIG_RELOAD`。同一时间只允许一个保存请求，销毁时等待线程退出。文件写入成功而服务未确认时分别报告两个结果。
- 删除、清空和重命名人脸通过服务提交，`GetAccountSaveStatus` 只有收到服务完成响应才返回 saved，其他情况返回 failed；服务不可用时不直接改库。列表读取失败返回空列表，不表示已完成删除。

日志页直接读取四个日志文件，清空失败保留当前显示。学习状态通过管道单独查询。密码不得写日志，退出时清零敏感缓冲区。

## DataPath 差异

锁屏组件和注册程序读取注册表 `DataPath`，空值回退到 ProgramData。[服务端](face-service.md#data-path)另有白名单。注册程序先提权，只处理隐式回退目录的权限，拒绝低权限所有者，仅对可信所有者修复 DACL。已配置的目录由安装器和服务管理。

## 验证

- 锁屏端运行凭据序列化、域路由与并发测试。实测登录和解锁、键鼠触发、切换密码或 PIN、取消、断流、超时和用户切换。50 ms 取消窗口要在正常和繁忙状态下复测。
- 注册端运行 `EnrollmentSupportTest` 和[页面回归](../BUILD.md#验证)。管理员 GUI 覆盖本地账户、MSA、空密码拒绝、三角度采集、锁屏释放、重连、保存与重载、撤回中断和重启恢复。
