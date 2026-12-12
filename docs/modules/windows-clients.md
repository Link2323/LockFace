# Windows 客户端组件

本文覆盖锁屏 Credential Provider 和注册控制台。两者都调用 `facelogin_common`，但运行环境、权限和 DataPath 处理不同。

界面支持简体中文和英文。语言偏好、显示翻译与持久化角度标签的边界见 [`localization.md`](localization.md)；右上角“外观与语言”菜单中的语言选择在下次打开时生效，锁屏按机器偏好显示。

## Credential Provider

目录：`src/provider/`

`LockFaceCredentialProvider.dll` 被 `LogonUI.exe` 以 COM Apartment 模型加载，实现 `ICredentialProvider` 和 `ICredentialProviderCredential`。它不是独立进程。

### 显示与认证

- 支持 `CPUS_LOGON` 和 `CPUS_UNLOCK_WORKSTATION`。
- 认证中途断流由 worker 的 200ms 源帧看门狗检测，沿现有状态消息立即更新磁贴为“摄像头画面已中断，请检查连接后重试”，随后保留相同原因作为可重试终态；英文通过原生文案表翻译。迟到状态不能覆盖终态，重试仍由用户按键/点击触发，不在锁屏端自动重连。源帧判断与全局 5 秒预算的优先级见 IPC 契约。
- 选中磁贴以当前状态作为系统大号标题（如“正在识别...”或“识别超时”），不再另显示固定的“人脸登录”；重试提示仍为独立小号文字。未选中的磁贴只保留固定名称“人脸登录”，不显示状态；Waiting 的安静等待与提示时序保持不变。
- `LockFaceProvider::ReadUserCountFromDatabase` 只读 `users.dat` header；无注册账号时隐藏磁贴。
- 登录与解锁行为一致：输入检测线程只在 `SetSelected()`（用户真正落到本磁贴）启动；`Advise()` 不监听全局输入，避免从未选中本磁贴的 MSA PIN 重置等流程中打字误开摄像头。`SetDeselected()` 先停止监听，再断开进行中的认证管道并释放摄像头；迟到响应由轮次 generation 和 `ShouldProcessPipeResponse` 一起丢弃。
- 输入触发采用 `input_trigger_policy.h` 的**边沿状态机**，不再读取 `GetLastInputInfo`，也没有静默窗、沉降窗或键盘重复速度假设。Raw Input 键盘 MAKE/BREAK 进入纯策略类；鼠标只轮询物理按钮状态，移动事件没有进入策略的入口，因此永不触发。输入线程以 10ms 粒度采样按钮并通过 `MsgWaitForMultipleObjectsEx` 泵送 `WM_INPUT`。
- 保留 Windows 原生锁屏壁纸时的产品语义：普通键盘键按一次即触发（壁纸阶段 MAKE 可能被吞，普通孤立 BREAK 仍算一次完整按压）；鼠标第一次点击只推走壁纸、第二次在凭据视图完成 DOWN→UP 后形成触发候选。鼠标候选有 50ms 可取消窗口，窗口结束仍检查停止事件，排队事件由 STA 校验 generation 和选中状态；`SetDeselected()` 停止监听并取消已开始的认证。50ms 是从 100ms 缩短的试用值，真实 LogonUI 下切换密码/PIN 是否仍能在认证前完成须锁屏验收，不能由取消回归代替。单纯移动鼠标只推走壁纸，不启动摄像头。Raw Input 注册失败时降级为凭据视图阶段的 `GetAsyncKeyState` 键盘边沿轮询。
- Waiting 磁贴初始文案为空。提示计时仅在输入线程所在桌面正接收输入（`GetUserObjectInformationW/UOI_IO`）、且前台窗口属于当前 LogonUI 进程时启动；壁纸停留时间不计入。前台凭据视图连续安静 300ms、没有仍按住的普通键或鼠标按钮时，才经 `WaitingPrompt` 事件显示“按下任意按键以开始人脸识别”。普通键释放触发优先于提示判断；按键仍按住或失去前台会重置计时并清空已显示提示（watcher 每 10ms 以电平方式复查，排队后失效的视图会在下一轮补发隐藏事件，STA 不二次否决，避免否决后与 watcher 可见状态镜像失步而丢提示）。此判断仅控制文案，不改变认证触发规则；前台状态无法确认时保持空白。`SetDeselected` 与中止认证回到 Waiting 时同样清空文案。成功状态保留“正在识别...”直到系统接管，不再显示成功横幅。提示时序由 `waiting_prompt_policy.h` 和 `CredentialConcurrencyTest` 覆盖，真实壁纸到凭据视图的切换仍须锁屏验收。
- Win+L 残留按**事件归属**排水：初始锁屏轮吞掉第一条 L 事件链（含任意数量自动重复直到 BREAK），没有本轮 MAKE 的 LWIN/RWIN BREAK 永不构成按压。它覆盖 Win+L 一起释放、先松 Win 后松 L、先松 L 后松 Win三种长按顺序，且不依赖重复延迟/频率。代价是无法从 CP 内区分“Win+L 的 L 尾巴”和“其它方式锁屏后立即第一次按 L”，后者保守地需要再按一次；这是保留壁纸且不增加锁前常驻输入代理时的明确边界。完整排水后下一次新按键立即触发。
- 失败磁贴使用独立的 `FailureRetry` 轮次：启动时快照当前仍按住的键和鼠标按钮，自动重复与释放尾巴都不触发，只有快照之后新的键盘 MAKE 或完整鼠标点击才调用 `StartExplicitRetry`。密码输入靠结构隔离：本磁贴无编辑字段，切换磁贴先停止监听；密码命令链接入口也主动停止 watcher，并断开可能已抢跑的认证管道。连接或请求写入失败时仍不自动重武装；重新选中磁贴后再武装。失败磁贴无命令链接，字段 4 显示“请按任意键重试”；原因文案与密码/重录指引规则保持不变。
- `STATUS:` 更新 UI；终态到达后先发送 `AUTH_ACK`，再进入凭据状态回调。
- 管道读写使用 overlapped 完成事件；`SetDeselected()` / `UnAdvise()` 通过停止事件和 `CancelIoEx` 立即取消，并在释放缓冲区前回收 I/O。管道读取不得阻塞 LogonUI 主线程。
- 单次认证从进入 `Authenticating` 起最多等待 5 秒，连接、请求写入和后台读取共用同一单调时钟截止时间。后台读即使只收到 `STATUS:` 或完全无响应也主动超时并关闭管道，界面显示“识别超时”；不依赖 `GetSerialization` 轮询。迟到终态不能放行凭据，重试另起一轮预算。

### 线程与事件生命周期

- `auth_interaction_policy.h` 中的 `TileSession` 在 STA 上维护选中状态、认证状态和事件代次。取消选中使旧事件失效，保留已就绪的交付和失败状态。显式重试必须先选中磁贴，回调重入后再次检查代次。
- Credential 的认证状态、账户字段、密码、序列化缓存、COM 事件接口和线程句柄只由创建它的 STA 访问。输入 watcher 只发布输入边沿；独立认证线程独占 `PipeClient`，同步执行连接、请求及 `ReadResponses`，不再另建管道读取线程。
- 后台通过 `m_cs` 保护的值消息队列及 `PostMessage` 唤醒 STA 的 message-only window；后台不读取认证状态、不调用 COM，也不等待 UI 回调。STA 在通知前完成整组状态更新；所有 getter 因而看到同一线程的完整状态。此方案替代审计最初的 GIT 建议，避免 STA join 与后台同步 COM 调用互等；依据 [COM STA 消息循环约定](https://learn.microsoft.com/windows/win32/com/single-threaded-apartments)。
- `SetDeselected`、Credential/Provider `UnAdvise` 和 Provider 析构先关闭队列入口、使 generation 失效，再取消并 join 输入/认证线程，最后擦除排队消息并释放相应事件引用。取消、join 时不持队列锁、不调用外部 COM；认证线程的停止事件一直保留到 pending I/O 回收和线程退出之后。
- 后台线程在创建前持有 Credential 引用，启动失败和退出时归还；Provider 在释放自己的 Credential 引用前显式停线程，避免遗漏 `UnAdvise` 时留下循环寿命。窗口分发和会通知 COM 的公共入口也持有临时引用，事件通知使用局部接口引用和文本副本，并在跨调用后检查 generation，防御同步重入撤销。
- COM 工厂在 QI 后归还构造引用；工厂、Provider 和 Credential 各持 DLL 实例计数，`DllCanUnloadNow` 只在实例与服务器锁计数均为零时允许卸载。仍被分发/调用持有的 Credential 因此也保护窗口过程的代码寿命。
- 成功重枚举中的 `UnAdvise` 保留 `Ready` 凭据/缓存；其他取消不会把旧轮次结果带入新认证。队列中的成功消息无论消费、取消或投递失败都清零后释放。后台无 COM 调用，因此不需要 GIT 或额外 COM 公寓初始化。
- `CredentialConcurrencyTest` 使用真实 STA 消息循环、事件接口替身、隔离测试管道及仅测试目标编译的 barrier 验证这些边界；不能替代 LogonUI 内的 Application Verifier/PageHeap 和锁屏实测。

### 凭据打包

认证成功后：

1. 解析并保留 SID、UPN、域/用户名和密码；服务传输域是本机名，不是 AD 域。
2. 用存储 SID 经 `LookupAccountSidW` 反查用户域和 SAM 用户名，只接受 `SidTypeUser`。域既非本机名也非 `MicrosoftAccount`/`AzureAD` 时判为 AD；UPN 含 `@` 不能作为 MSA 的充分条件。SID 查询失败时拒绝序列化，不退回 MSA 路径。
3. AD 和无 UPN 的本地账户使用 Negotiate + `KERB_INTERACTIVE_UNLOCK_LOGON`，域/SAM 分字段写入、字符串使用相对偏移，密码先经 `CredProtectW` 保护。Provider 将使用场景传入 Credential：登录为 `KerbInteractiveLogon`，解锁为 `KerbWorkstationUnlockLogon`。
4. MSA 和现有在线账户路径保留 MSV1_0 + `CredPackAuthenticationBufferW(flags=0)`，有 UPN 时仍使用纯 UPN。本地 SAM 关联 MSA（本地域 + UPN）沿用该路径。
5. 缓存成功的序列化字节及认证包，以便 LogonUI 重复请求；原始密码在所有退出路径清零，缓存于失败、结果回报和销毁时清零。

旧 AD 录入不需要迁移数据库或重录：SID 反查在提交时纠正域/SAM，不修改 `users.dat` 或 IPC 格式。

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

原生宿主位于 [src/console/](../../src/console/)，页面源码位于 [web/](../../web/)。

控制台在当前会话的管理员私有命名空间中创建单实例互斥体，创建失败即退出。WebView2 在注册宿主对象前设置导航限制，只允许首次 NavigateToString 导航（about:blank 或与替换版本号和窗口样式后的内嵌 HTML 逐字节一致的 UTF-8 Base64 数据页面），取消后续顶层导航、子框架导航及新窗口。日志和学习状态中的动态字段按文本转义。

`LockFaceConsole.exe` 是管理员运行的 Win32 + WebView2 应用。`EnrollmentWizard` 负责预览、采样和录入流程，协调采样、配置与账户模块调用；`WebviewHost` 把后端通过 `IDispatch` 暴露给嵌入的 `index.html`。

账户列表、补录角度和采集后的去向均通过 `BeginAccountQuery` 和 `PollAccountQuery` 异步读取。一次查询使用同一份账户元数据计算人脸列表、数量和账户转换状态。失败时显示读取错误并停止当前操作。切换页面或撤回同意会丢弃未完成的回调。首次后台查询在无撤回待办时一并检查历史机器 SID 和空 MSA UPN，必要时调用一次身份更新并使用服务确认的快照。窗口销毁前等待查询结束。

注册端的 Windows 会话查询与密码验证集中在 `session_identity.*`；`service_client.*` 管理数据库重载、配置重载和学习状态查询的管道连接、等待及 ACK；`log_viewer.*` 管理四个固定日志来源的读取、旧 UTF-16 兼容和清空。它们与 `enrollment_accounts.*`、`privacy_withdrawal.*` 一起组成 `facelogin_enrollment_support` 静态库，供 Console 与独立测试使用，不依赖 WebView2、相机或推理模型。

预览与注册使用 [`src/vision/`](../../src/vision/) 的相机和推理库，录入消息使用 [`src/storage/`](../../src/storage/) 的 `facelogin_enrollment_protocol`。注册程序通过 IPC 请求服务保存凭据和管理人脸，只有服务端链接凭据数据库实现并读写主库。

录入模型继续使用 ONNX Runtime CPU 推理。Console 在首次模型初始化前将默认 intra-op 线程数限制为 4（逻辑核心数较少时沿用更小默认值，显式 `FACELOGIN_ONNX_THREADS` 优先）；服务的线程策略不变。已初始化模型在 Console 进程内复用，停止预览时释放相机和曝光会话、清除帧缓存，恢复时重新准备相机与曝光，不重复加载模型；模型文件更新后须重启 Console 才会重新加载。

预览仅处理真实相机序号递增的新帧：`GrabFrame` 的可选 `afterSequence` 在相机锁内、像素拷贝之前拒绝旧缓冲帧；原有调用默认仍可读取最新缓存。无新帧时预览线程短暂休眠，缓存向采集端传递真实相机序号与不可变共享图像，避免重复拷贝和把同一相机帧计作多个样本。前台有人脸时检测目标间隔为 66 ms，连续 3 秒无脸后及窗口失焦时为 200 ms，画面编码仍跟随新相机帧；采集中逐新帧检测。最小化时若没有采集则释放相机，恢复时按最小化前状态重新开启；进行中的采集保持运行。

预览 JPEG 按页面报告的 canvas 物理像素尺寸等比缩小，不放大；采集保留原始分辨率。页面仅在画面或布局/DPI 变化时重画背景，标注单独变化时只重画标注，重复轮询不重设 canvas 尺寸或重绘。WebView2 宿主方法 `GetLatestFrameAndFaces(version)` 在缓存锁内比较版本：未变化返回空字符串，变化时返回 `<version>\x1E<JPEG data URI>\x1E<faces JSON>`。版本按图像或标注内容变化递增，清空缓存时也递增，页面每次开始预览传空版本强制同步；版本用十进制字符串传递。空响应仍检查布局/DPI 变化，不重复传输图像。

控制台 UI 线程由 WebView2 初始化为 STA。DirectShow 预览必须复用该 COM 公寓，不能再次请求 MTA，否则会得到 `RPC_E_CHANGED_MODE` 并使预览在模型初始化前失败。服务 worker 则在其自己的 MTA 中运行。 预览与解锁共用 `WebcamCaptureDS`（face exposure tune 在其调用链上），两侧曝光行为一致；预览分辨率 1280×720、worker 640×480，驱动 AE 为传感器级测光不受分辨率影响。

“摄像头曝光与增益”提供“LockFace 自动调节”和“沿用摄像头设置”两种模式，分别对应 `exposure_control` 的 true 和 false。新安装和缺少该字段的旧配置默认由 LockFace 自动调节。保存后通知服务重载配置。若切换模式时预览正在运行，控制台在 UI 线程重建预览。选择“沿用摄像头设置”时不创建 `PreviewExposure`，预览和录入沿用驱动当前设置，不强制恢复自动模式。保留已有的曝光缓存，重新开启后可继续使用。

`preview_exposure.*` 的 `PreviewExposure` 管理预览曝光会话：启动回放、初次调节、后台 watch、冷却计时及待确认恢复状态。`EnrollmentWizard` 保留相机、模型和预览线程所有权，在线程启动前准备曝光会话，帧线程逐帧调用观察入口，停止并 join 后释放会话。回放策略与认证共用 `ReplayExposureState`，模型加载与认证预热各自吸收回放等待时间。预览启动调节和后台曝光 watch 共用一份会话内待确认恢复状态。调节写入的稳定测量中断后，watch 每 3 秒遇到落带人脸时可用共享稳定门接续复核，不受写参数的 10 秒冷却限制；仅参数与手动模式在测量前后一致、严格递增的新帧已稳定且仍落带时保存 `camera_tune.state`。复核不写硬件，采集时跳过，停止或采集中止确认，重新建图清除旧状态；帧缓存仍由原 mutex 保护。身份/PAD 结果不能代替曝光稳定证据。

`preview_frame_encoder.*` 独立管理 WIC 工厂与逐帧 JPEG/Base64 编码，质量维持 0.70。WIC 从原图的 RGB24 内存创建位图，不再分配并逐像素填充 BGRX 临时缓冲；原始图像保持只读。工厂在 UI 的既有 COM 公寓中创建，预览线程串行编码，join 后销毁；模块不初始化或反初始化 COM。编码各阶段失败时返回空输出，临时 COM 对象自动释放。

### 隐私同意门

注册勾选只授权本人的本机人脸登录处理，不包含接受免责或放弃法定权利；安装勾选仅确认阅读。文书见 [`privacy-notice.txt`](../legal/privacy-notice.txt)。

摄像头启动前每个 Windows 用户需通过 `js/consent.js` 的同意门（首次仍是明示勾选）。接受记录及独立的撤回标记按用户保存在 `HKCU\SOFTWARE\LockFace`（`ConsentVersion` + `ConsentTime`，与安装器 HKLM 阅读确认记录同名但相互独立；不含人脸模板，与账户关联时仍可能属于个人信息）。版本号由 `WebviewHost.cpp` 运行时从 exe 旁 `PRIVACY.txt` 的 `版本：x.y` 行解析：记录版本与当前文书一致且无待完成的撤回时启动静默放行；文书改版、无记录或撤回后重新弹门。录入页采集按钮上方选项行（多角度录入同一行）右侧的同意状态胶囊实时反映记录状态，点击可查看隐私说明：存在当前或旧版本同意记录时提供“撤回同意”（无需先同意新版），无记录时提供“重新同意”。重新同意会打开勾选确认弹窗，确认后恢复预览，不自动开始采集；撤回立即吊销本次会话的同意、结束前端采集计时器、清空密码输入并停相机，宿主回收采集线程及丢弃未保存的样本；随后通过已验证的 SYSTEM 服务执行当前账户的删除与备份清理。服务删除前由 `privacy_withdrawal.*` 写入 `ConsentWithdrawalPending=1`（REG_DWORD）并刷新至磁盘。只有服务确认删除、旧同意记录清理并刷新之后，才移除待处理标记并再次刷新；任一步失败均不显示完成。即使同意记录部分清理、程序中断或重启，独立标记仍阻止自动恢复预览、重新同意、采集及录入保存，并提供“重试撤回”；读取失败或标记类型/值异常同样阻止这些操作。注册端使用独立 `WITHDRAW_CONSENT` 请求；服务先持久记录待办并停用该账户认证，随后删除并在失败时自动重试。下次启动注册程序时会自动重新提交 HKCU 中未完成的撤回，成功后完成本用户同意记录清理。服务无法连接或尚未持久接受请求时，此前的人脸登录仍可能可用；HKCU 标记本身不替代服务端停用。原生 `StartPreview`（含解锁/恢复）、`CaptureFaceSamples` 和保存入口也复核此状态。接受新同意必须成功写入记录后才能放行当前会话。删除之后重新同意仍须重新录入人脸。卸载时安装器清理各用户 hive 下的该键（见 [installer.md](installer.md) 卸载语义）。

同意会话切换时，`consent.guardCurrent` 使撤回前排队的启动提示、密码保存/人脸追加和摄像头保存后的预览恢复失效；重新同意不会恢复这些旧任务。重新同意成功后清理采集页旧横幅及其定时器，再执行本次采集或预览。预览图片完成、轮询和遮罩隐藏回调另按每次预览的代次校验，停止/重启后丢弃旧回调，避免旧帧绘制、重复轮询、遮罩提前消失或旧摄像头结果打断新采集。摄像头选择若尚未送达宿主，撤回会取消该排队请求并释放控件；若已送达则仍收取保存结果并释放控件，过期的相机和通知副作用被跳过。

预览下方胶囊的所有写入经过 `ui_common.setCaption`。同意后先显示启动中，预览控制器通过 `beginPreviewStatus` 在第一张可解码画面到达时切到就绪，宿主启动失败则切到失败；状态按钮重新同意、采集入口重新同意、首次启动和切回录入页共用该路径。每次新的采集指导、取消、失败或隐私提示都使旧预览状态更新失效，首帧迟到不会覆盖较新的胶囊内容。空闲帧数轮询仅在首帧就绪且存在有效正数帧数时更新，不再用初始零帧状态覆盖启动或就绪提示。

未同意时统一由 `consent.showConsentRequired` 更新持久遮罩和底部胶囊；拒绝同意或切回录入页不再重复发送同义横幅，也不会覆盖仍在显示的撤回成功结果。撤回成功、撤回失败和其他操作结果仍使用横幅；采集页横幅层级高于不透明的摄像头遮罩，保证相机关闭时结果和错误也可见。

### 账号身份

`enrollment_accounts.*` 的 `EnrollmentAccounts` 集中处理模板保存、人脸管理及账户身份修复，所有数据库查询与修改都经服务执行；`EnrollmentWizard` 和账户管理模块均不直接读写数据库。录入、重命名和身份更新通过管理 IPC 等待服务原子保存及确认；单脸删除、清空账户和撤回也由服务执行，确认成功前不显示完成。服务确认落盘后消费采样证明。数据库解析失败时终止本次写入。账户变化提示的状态、脸数和当前 UPN 来自同一次查询快照。

`session_identity.*` 在构造时读取身份快照，账号变化检测与密码验证时重新查询当前会话。身份来源为：

1. `GetUserNameW` 获取 SAM 用户名。
2. `GetUserNameExW(NameUserPrincipal)` 获取 UPN。
3. UPN 不可用时，仅从当前进程令牌的已启用 MSA 身份组解析邮箱，不使用机器级 IdentityStore 缓存。
4. 当前进程令牌的用户 SID 为身份主源；仅在令牌读取失败时才按 UPN/SAM 查询，并拒绝非用户 SID，避免机器名与用户名相同时误取机器 SID。
5. `src/common/account_identity.*` 用该 SID 反查域/SAM；本机、AD、MicrosoftAccount、AzureAD 分别识别。AD UPN 保留供身份使用，不参与 MSA/local 自动修复和变化提示。身份域不明确时不执行密码校验或账户绑定刷新。

检测 MSA ↔ local 变化时必须保留已有脸并正确更新/清除 UPN。人脸录入要求账户具有 Windows 或 MSA 密码。

### 多角度注册

`enrollment_capture.*` 的 `EnrollmentCapture` 拥有采样线程、角度进度、活体状态和未保存样本。`EnrollmentWizard` 仅提供受 `m_frameCacheMutex` 保护的帧快照，模型保持存活直到采样 `Stop()` 返回。每次采集固定使用启动时的活体阈值，设置更新对下一次采集生效。重复启动在采样尚未退出时直接失败，不阻塞 UI；取消请求与线程实际完成分别记录，只有完成后才能恢复曝光调节或导出用于保存的样本快照。重新采集某个角度时，一并丢弃该角度和后续角度的旧样本及计数。

保存入口通过 `CopyCompletedSamples` 获取已校验的独立快照，不再直接读取工作线程的样本数组；`enrollment_templates.*` 先检查样本维度、有限值和分组完整性，再逐角度检查一致性、平均并归一化；所有模板准备成功后才进入凭据库更新，失败不会返回部分模板。保存成功后清除会话样本和活体证明。`done` 表示线程已退出；宿主 `GetCaptureStatus` 的 `failureReason` 区分无新画面、未检测到人脸、活体拒绝、活体超时、推理失败和采样未完成，页面按原因给出恢复建议。

活体和采样两个阶段共用 `enrollment_capture_health.h` 的新帧看门狗：连续 5 秒没有新的相机序号便结束本次采集，重复缓存帧不能续期，已有部分样本也不豁免。持续有新画面、等待用户转头时不触发此超时；活体检查自身仍受 8 秒时限约束。这是注册流程的断流保护，与锁屏认证的 5 秒总预算独立。

每个正面/左转/右转角度独立执行：

1. SCRFD bbox + 5 点和 yaw 门控。
2. 双 MiniFAS PAD。
3. 收集该角度的 128-D SFace embedding。
4. 做角度内一致性检查。
5. 每角度独立准备一条模板，通过服务在一次事务中保存整批记录。

跨角度禁止平均 embedding。三个角度正好占满当前 `kMaxFacesPerUser = 3`。

### 密码与保存

- `LogonUserW` 验证密码：本地账户使用本机 SAM；MSA 保留 UPN + 空域的交互式路径；AD 使用 SID 解析得到的域/SAM 和交互式登录。
- 空密码账户不支持录入或人脸解锁。
- 密码通过加密专用 IPC 交给经 SCM PID 和 SYSTEM 令牌验证的服务，由服务使用用户作用域 DPAPI 加密后返回密文，再提交服务写入 V8 `users.dat`。服务不可用时注册和密码更新失败；不回退到注册进程或机器作用域加密。
- 数据库查询、模板保存、重命名和身份更新统一通过 `ENROLLMENT_V1` 管理 IPC，由服务在 SYSTEM 身份下解密、原子提交并返回本人元数据；注册端不加载磁盘库或既有模板。服务查询与写入按实际客户端令牌 SID 授权，历史机器 SID 修复也在服务端校验。批量替换保持各角度独立，响应丢失视为结果未知；服务确认成功后才消费采样证明并显示完成。精确重放同一追加模板不会重复增加记录。服务端保存后不再需要注册端额外 `RELOAD_DB`。管理、密码保护及删除连接在 5 秒内重试 `ERROR_PIPE_BUSY` 和 `ERROR_FILE_NOT_FOUND`，覆盖服务在每次 ACK 后关闭并重建单实例管道的空隙；重连后仍验证 SCM PID 与 SYSTEM 令牌，发送后的失败不自动重放写操作。
- 设置页读取配置失败后禁止提交旧快照。摄像头枚举或解析失败时仍保留已配置的设备选项。禁用的学习参数按读取值保存，恢复界面默认值不会修改它们。
- 配置保存的 `BeginConfigSave` 在 UI 线程写文件、更新本地配置及处理相机重启，随后由后台线程等待 `CONFIG_RELOAD` 确认；页面通过 `GetConfigSaveStatus` 轮询原子状态，等待期间可以切页或最小化，同一时间只允许一个配置保存请求。窗口关闭后控制器析构会 join 有界请求线程，避免线程访问已销毁对象；相机及 COM 操作不进入该线程。服务拒绝或未确认时明确提示配置已保存但服务未确认，不能报告已生效；服务侧重载失败仍保持 fail-closed。摄像头选择弹窗内显示保存错误，并在请求结束后恢复重试按钮。
- 删除、清空和重命名人脸通过服务提交，`GetAccountSaveStatus` 只有收到服务完成响应才返回 saved，其他情况返回 failed；服务不可用时不直接改库。列表读取失败返回空列表，不表示已完成删除。
- 服务日志直接读取 `<DataPath>\log\service.log`，避免大 JSON 经过固定管道缓冲区。

### WebView2 边界

- `index.html.in`、`web/styles.css` 与 `src/console/` 下的 JS 模块在 CMake 配置时按 `ENROLLMENT_JS_SOURCES` 列表顺序拼接为单个 `index.html`，编译进 `LockFaceConsole.exe`；修改任一源文件后必须重建 C++ 目标。
- 预览每 100ms 通过本地宿主 `GetPreviewHealth` 检查源帧新鲜度，不访问服务管道。后台开始预览时重置单调计时，仅在取得新源序号并发布帧缓存后续期，同时报告当前相机会话是否已有首帧；相同 JPEG 不代表断流。正常出画后，连续 200ms 无新源帧、图像解码或桥接停滞时，显示持久的中英文中断提示和“重新连接”入口，前台通常在约 200–300ms 显示；首次启动或原生恢复后尚无首帧时，源帧等待仍允许 5 秒，首张画面解码和启动期桥接同样允许 5 秒。新帧恢复后自动收起。最小化和锁屏导致的主动释放保持安静，恢复启动失败则提供重连；WebView2 定时器被挂起或 UI 线程阻塞时不能保证前台检测时延。
- 预览出画后，若原生源帧连续 1 秒未更新且没有进行采集，前端调用 `StopPreview` 释放旧图并停止轮询，保留中断提示，等待手动重连。短暂断流可自行恢复。单独的解码或桥接停滞不触发释放。此检测不能识别驱动持续提交新序号但图像内容已经冻结的情况。
- “重新连接”经 `ReconnectPreview` 在 UI 线程复用 `RestartPreview`，先释放再按当前配置重建相机，不切换到其他设备。一次点击可在 3 秒内发起最多 3 次原生重连，间隔 200ms，已开始的同步调用可能超过该窗口。前端按预览代次丢弃切页、停止或撤回授权前排队的请求，并阻止重复点击和采集中重连；原生入口另拒绝锁屏、最小化或采样线程尚未退出时的重连。重连后等待新会话首张可解码画面，不恢复旧采集任务。
- JS 桥接的 dispId 清单以 `WebviewHost.cpp` 为准，不在文档复制。
- 日志页四个日志来源直接读文件；"学习状态"视图也通过公共管道查询（`LEARNING_STATUS`，响应为单条 JSON 内存快照，服务重启清零），客户端按 10s 节流——公共管道单实例，不得演变成高频轮询。
- 四个文件日志来源均检查清空操作的布尔结果；失败时保留当前显示内容并提示失败，Console 的内存环形缓冲只在文件清空成功后清理。
- 禁用右键菜单和开发者工具。
- Console 外观由标题栏齿轮的显示模式菜单控制：浅色 / 深色 / 跟随系统，默认跟随系统；选择经 `SetThemeMode` 写入 `HKCU\SOFTWARE\LockFace\ThemeMode`（缺省或非法值视为跟随系统）。页面由 `js/theme.js` 在首帧前把解析结果钉到 `<html data-theme>`（跟随系统经 `prefers-color-scheme`/matchMedia 解析并持续跟随），CSS 深色变量挂在 `data-theme="dark"` 上，采用 Codex 中性灰色阶（深色背景 `#181818`）；C++ 读同一偏好决定 DWM 标题栏背景与文字、WebView2 默认背景和启动填充（跟随系统时读 `AppsUseLightTheme`），运行中修改系统主题无需重启。
- 支持 `ICoreWebView2Settings9` 拖动区域的运行时使用一体式顶部：隐藏原生标题栏，保留页面品牌区，以 `app-region: drag` 支持原生拖动和右键系统菜单；右上角最小化、关闭按钮经宿主投递窗口消息，保留系统缩放边框和阴影，禁止最大化。旧运行时保留原生标题栏并隐藏页面窗口按钮。页脚只显示版本和许可入口。
- 所有页面共用 630 CSS px 的固定客户区高度（默认宽度 680、可调范围 420–680 CSS px），为 640×360 横屏预览及采集进度留足空间。预览仍完整等比显示，画面和人脸框共用同一映射，不裁切源画面。
- `WM_WTSSESSION_CHANGE` 在锁屏时释放摄像头，解锁后仅当锁屏瞬间预览在跑（录入页可见）才恢复——JS 层切到人脸/设置/日志页即关相机，无条件恢复会让相机亮在无预览的页面背后。
- 帧缓存由 `EnrollmentWizard::m_frameCacheMutex` 保护。
- 用户数据目录固定为 `%LOCALAPPDATA%\LockFace\WebView2`（`WebviewHost.cpp` WM_CREATE 显式传入并递归创建；实际值与创建失败 HRESULT 均写 console.log(原名 enrollment.log)）。创建环境前会删除本进程的 `WEBVIEW2_USER_DATA_FOLDER` 环境变量：官方 loader 对该变量只检查存在性、不检查空值，宿主（如 Wails 安装器经 go-webview2 `preventEnvAndRegistryOverrides` 置空）遗留的空值会静默覆盖代码传参、回退到 exe 旁默认路径——在 Program Files 的 ACL 下 browser 子进程写不进去，controller 创建 19 秒后 E_ABORT。

## DataPath 差异

Credential Provider 和 Enrollment 直接信任注册表 DataPath，读取不到时回退 ProgramData；只有服务使用 `ResolveSecureDataDir` 白名单。Enrollment 先提权，仅对无 DataPath 时的隐式回退目录通过 `src/common/acl_util.*` 指定 Administrators 所有者及受保护 DACL；现存低权限所有者被拒绝，可信所有者的宽松 DACL 才可修复。已配置目录的 ACL 由安装器/服务管理，避免用 Console 的 EXE 目录误判服务开发树。Enrollment 记录失败，服务启动时检查并 fail-closed；服务另对 `data\` 整个子树去掉普通用户读取授权。服务开发模式下数据目录恰为其 EXE 目录时跳过。因此修改路径逻辑必须同时检查：

- `src/provider/dllmain.cpp`
- `src/provider/LockFaceProvider.cpp`
- `src/console/main.cpp`
- `src/console/EnrollmentWizard.cpp`
- `src/common/data_path.*`
- `src/common/acl_util.*`
- `src/service/FaceService.cpp`、`src/service/request_dispatcher.cpp`、`src/service/authentication_coordinator.cpp`

不要因为默认安装结果一致，就假设三组件共享同一解析实现。

## 验证

Credential Provider 改动：

- Release 构建
- 键盘/鼠标触发、取消及密码磁贴切换
- COM 注册/注销
- 无用户时磁贴隐藏
- 登录与解锁场景
- 服务不可用/超时/用户切换
- 密码缓冲区和日志审计

Enrollment 改动：

- 构建 `LockFaceConsole`；服务控制通信和日志改动还需构建、运行 `EnrollmentSupportTest`（独立测试管道、临时日志目录）及 `IpcProtocolTest`
- 管理员启动与提权
- 预览/锁屏摄像头释放
- 三角度采集与一致性拒绝
- 本地账号、MSA、空密码账户拒绝录入
- 保存、热重载、删除/重命名人脸
- 修改页面模板、样式或脚本后确认实际重建并嵌入新 UI

采集页面由 `capture_flow.js` 管理整轮状态、轮询与角度间延迟。取消、失败和完成统一结束本轮，清理定时器并使旧回调失效；下一轮保留独立代次，避免快速重试时旧回调启动下一角度或覆盖提示。页面其余逻辑按领域拆分为 `web/js/` 下的 JS 模块（`ui_common`/`preview`/`capture_ui`/`navigation`/`settings`/`faces`/`account_refresh`/`enroll_save`/`logs`/`app_main`），宿主调用与呈现分散其中；跨模块共享状态收在所属模块闭包内（`previewCtl`、`captureCtl`、`navCtl` 等），HTML 内联 onclick 引用的处理器保持全局函数。

人脸管理中的单脸删除和清空账户也通过服务执行，未确认时报告失败并允许重试，不再使用“本地已保存但未重载”的删除结果。重命名和录入仍使用保存后重载机制；存储层拒绝过期快照，防止并行注册窗口恢复已经删除的数据。
