# IPC 契约

本文定义 LockFace 运行期命名管道的兼容边界。实现事实源是 [`src/common/ipc_protocol.h`](../../src/common/ipc_protocol.h)、[`src/common/ipc_protocol.cpp`](../../src/common/ipc_protocol.cpp)、[`src/service/pipe_server.cpp`](../../src/service/pipe_server.cpp) 和各客户端读写代码；本文用于解释跨文件约束。

## 参与方

- 服务端：`LockFaceService.exe`
- 认证客户端：LogonUI 中加载的 `LockFaceCredentialProvider.dll`
- 管理客户端：`LockFaceConsole.exe`，通过管道发送 `ENROLLMENT_V1:...` / `RELOAD_DB` / `CONFIG_RELOAD` / `LEARNING_STATUS` / `PROTECT_PASSWORD:...` / `DELETE_ENROLLMENT:...`

安装器不参与运行期 IPC。注册控制台的服务日志页面直接读取 `<DataPath>\log\service.log`，以避开固定消息缓冲区限制。

## 传输层

| 项目 | 当前契约 |
|---|---|
| 管道名 | `\\.\pipe\LockFacePipe` |
| 类型 | `PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT` |
| 实例数 | 1，串行处理客户端 |
| 编码 | Windows `wchar_t`，即 UTF-16LE |
| 分帧 | 使用命名管道消息边界，无长度前缀 |
| 服务端消息读取上限 | 65536 字节（UTF-16，含 NUL）；管道内核缓冲提示仍为 `ipc::PIPE_BUFFER_SIZE = 4096` |
| 远程访问 | `PIPE_REJECT_REMOTE_CLIENTS` |

服务端的 `ConnectNamedPipe` / `ReadFile` / `WriteFile` 与 Credential Provider
的 `ReadFile` / `WriteFile` 均使用 overlapped I/O。完成事件与停止事件同时
等待；超时或停止时必须 `CancelIoEx`，并在释放 `OVERLAPPED`、事件和缓冲区
前用 `GetOverlappedResult` 回收完成状态。`PIPE_WAIT` 仍表示消息管道的阻塞
语义，不代表实现通过 sleep/peek 轮询。

通用客户端和服务端写入时包含结尾 `NUL`，接收端会剥离尾随 `NUL`。注册控制台的部分单向通知按 `msg.size() * sizeof(wchar_t)` 写入，不携带 `NUL`，因此任何接收端都不得把 `NUL` 当作唯一消息边界。

当前没有应用层分片/重组；服务单条读取上限 65536 字节，注册端有界拼接 message-mode 的 `ERROR_MORE_DATA` 响应，拒绝奇数字节及超限。认证消息及 CP 缓冲区保持原上限；新增大载荷须检查所有消费者。

## 访问控制

- 服务模式下有效主体为 SYSTEM + Administrators。
- ACL 构造还会尝试加入当前进程用户；正式服务以 SYSTEM 运行。
- 管道拒绝远程客户端。服务每次建管道均要求首实例，名称被占用时拒绝加入，等待至多 250 ms 后重试，服务停止事件可打断等待。
- CP 和注册端对正式管道统一使用 identification 级别 SQOS，写请求前验证服务端 PID 匹配 SCM 中运行的 LockFaceService，且进程令牌用户为 SYSTEM。校验失败关闭连接。
- 正式管道读取 AUTH_REQUEST 后先模拟客户端并读取令牌用户 SID，仅 SYSTEM（S-1-5-18）可以触发认证并接收凭据。仅有管理员组成员资格不足以发起认证。独立命名的开发测试管道可在普通测试进程中测试分发。
- 明文密码只存在于注册加密请求、认证成功消息和短生命周期内存中；禁止记录消息全文，使用后必须清零。
- 处理 `PROTECT_PASSWORD` 时，服务端模拟客户端后，以 `OpenThreadToken(TOKEN_QUERY, OpenAsSelf=TRUE)` 获取客户端令牌，恢复自身身份，再对显式客户端令牌检查 SYSTEM/启用的 Administrators 成员资格；失败时拒绝请求，不回退到服务进程令牌。加密始终在恢复服务身份之后执行。

## 消息表

单次认证上限由 `ipc::AUTH_TIMEOUT_SECONDS` 定义，当前为 **5 秒**。Credential Provider 从 `StartAuth` 进入认证状态起使用单调时钟计时，连接、发送请求和等待终态共用同一截止时间；`STATUS:` 不延长预算。服务收到 `AUTH_REQUEST` 后建立本轮截止时间，模型等待、相机初始化、曝光准备、身份绑定和 PAD 均计入；阶段切换不重新计时。

时限耗尽返回 `AUTH_TIMEOUT`。即使服务不回应，CP 的后台 overlapped 读取也在自身截止时间主动取消 I/O、关闭管道，并以本地 `AUTH_TIMEOUT` 驱动同一失败状态，不依赖 LogonUI 再次调用 `GetSerialization`。截止时间之后收到的终态不用于放行凭据；结束本轮后按原重试交互发起新一轮。Windows 接收凭据后的登录处理不属于人脸识别预算。

认证开始供帧后，连续 200ms 取不到递增源序号时，worker 在下一次采集检查中推送 `STATUS:摄像头画面已中断，请检查连接后重试`，并以同文案的 `AUTH_ERROR` 结束本轮；正常帧间隔或不足阈值的短暂缺帧允许恢复。首次供帧前仍受相机准备及全局预算约束。取消或已耗尽的全局截止时间优先保持各自终态；断流判断不重置预算、不减少身份或活体证据，也不自动切换设备或发起新一轮。

| 消息 | 方向 | 当前行为 |
|---|---|---|
| `AUTH_REQUEST` | CP → 服务 | 发起一次认证 |
| `STATUS:text` | 服务 → CP | 推送非终态 UI 文本 |
| `AUTH_SUCCESS:...` | 服务 → CP | 返回认证凭据，格式见下 |
| `AUTH_TIMEOUT` | 服务 → CP | 全局认证时限耗尽 |
| `AUTH_ERROR:message` | 服务 → CP | 无人脸、PAD 失败、模型异常、无注册用户等终态错误 |
| `AUTH_ACK` | CP → 服务 | CP 已复制并擦除终态传输缓冲区；服务最多等待 2 秒 |
| `RELOAD_DB` / `RELOAD_OK` | 控制台 ↔ 服务 | 凭据数据库保存后热重载；客户端必须保持双向连接并等到 `RELOAD_OK`，不能写完即关闭 |
| `DELETE_ENROLLMENT:SID:faceId` / `DELETE_ENROLLMENT_OK` / `DELETE_ENROLLMENT_ERROR` | 控制台 ↔ 服务 | 服务在存储锁内执行删除、清理备份与原子保存；faceId 为 uint32 十进制，0 删除整个账户，正数删除指定脸，目标不存在视为成功。SID 须合法；服务显式验证客户端 SYSTEM/启用的管理员组。客户端验证 SCM PID 与 SYSTEM 服务身份，收到 OK 才显示完成，并回 `CONTROL_ACK`；连接或响应丢失可安全重试。服务不可用时不回退到注册端直接写库。详细保存失败语义见 users.dat 契约；产品组件须同步升级。 |
| `WITHDRAW_CONSENT:SID` / `WITHDRAW_CONSENT_OK` / `WITHDRAW_CONSENT_ERROR` | 控制台 ↔ 服务 | 专用撤回请求；规范 SID 必须等于实际客户端 TokenUser SID，服务验证管理员/SYSTEM 权限及自身 SYSTEM 身份。先持久保存服务端待办，禁止该账户匹配与凭据解密，再删除账户及恢复文件。删除或提交失败仍保持禁用，启动及运行期间自动重试；服务待办清理完成才返回 OK。客户端验证 SCM PID/SYSTEM 并回 `CONTROL_ACK`，仅 OK 后清理 HKCU 同意及待办。ERROR 或连接丢失不能证明服务是否已接受撤回，必须保留客户端待办；重复请求幂等。服务收到请求之前不能保证认证停用。 |
| `CONFIG_RELOAD` / `CONFIG_RELOAD_OK` / `CONFIG_RELOAD_ERROR` | 控制台 ↔ 服务 | 配置热重载；无效活体配置保持 fail-closed |
| `PROTECT_PASSWORD:password` / `PROTECT_PASSWORD_OK:HEX` / `PROTECT_PASSWORD_ERROR` | 控制台 ↔ 服务 | 仅加密，SYSTEM 服务使用用户作用域 DPAPI；密码为前缀之后全部字符（可含冒号），1..256 个 UTF-16 code units，不含内嵌 NUL。响应为 2..4096 字节密文的大写十六进制编码，客户端读取后回 `CONTROL_ACK`；无解密接口，无机器作用域回退 |
| `LEARNING_STATUS` | 控制台 ↔ 服务 | 只读查询渐进式学习状态；响应为单条 JSON（`enabled`/`gate_cap`/`faces[]`/`recent[]`，无 OK/ERROR 后缀），服务端同步组装。数据为内存快照，服务重启清零（持久事实源是日志）。客户端读取后回 `CONTROL_ACK`。管道单实例，控制台侧按 10s 节流，不得变成高频轮询 |
| `CONTROL_ACK` | 控制台 → 服务 | 控制台已读取 reload 响应；服务最多等待 2 秒 |

## 注册管理 V1

`ENROLLMENT_V1:` 后为二进制载荷的大写十六进制，每个字节对应两个 UTF-16 字符。请求及响应含终止 NUL 均不得超过 65536 字节；无网络或新管道。注册端发送前验证 SCM PID 和 SYSTEM 令牌，服务端验证启用的管理员/SYSTEM 权限、取得实际客户端 TokenUser SID，并恢复服务身份后进行 DPAPI 操作。请求中 SID 不得选择他人账户。

请求按 Windows x64 小端编码：uint32 操作（1 查询、2 批量模板保存、3 改名、4 身份更新）；四个长度前缀 UTF-16 字符串 username/upn/sid/previousSid（上限 256/256/512/512）；uint32 密码密文字节数及 blob（0 或 2..4096）；uint32 replace（0/1）；uint32 faceId；长度前缀 label（≤64）；uint32 模板数（≤3）；逐模板的长度前缀 label（≤64）、float yaw/pitch、128 个 float。向量须有限且范数在 [0.9,1.1]，角度有限且绝对值≤90。字符串不得含内嵌 NUL，拒绝尾随字节。

成功响应 `ENROLLMENT_OK:` 后同样编码：uint32 found（0/1）；长度前缀 username/upn/sid；uint32 faceCount（≤16）；逐条 uint32 id 和长度前缀 label。**响应不含模板、密码或密码密文**。失败为 `ENROLLMENT_ERROR`。客户端收到后发送 `CONTROL_ACK`。服务原子保存成功后才返回成功；响应丢失时结果未知，界面不能报告完成。追加完全相同的模板请求不会重复增加记录；批量替换在同一提交中完成。注册端不能回退直接写库。

所有查询及修改绑定客户端实际 SID；历史非用户 SID 只在记录 SAM 名与实际用户 SID 解析出的 SAM 名相同时进入修复，不能用 UPN 或自报用户名选择其他账户。身份更新携带 previousSid，密码 blob 为空表示保持原密码。旧 `RELOAD_DB` 保留用于显式重校验，注册保存不再依赖它确认第二次重载。

## `AUTH_SUCCESS` 当前格式

```text
AUTH_SUCCESS:SID:UPN:DOMAIN\USER:PASSWORD
```

解析规则：

1. 去掉 `AUTH_SUCCESS:` 前缀。
2. 按载荷中的前三个冒号切分 `SID`、`UPN`、账户字段。
3. 第三个冒号后的全部字符都是密码，因此密码可以包含冒号。
4. SID、UPN、域名和用户名不得包含冒号。
5. UPN 可为空，本地账户仍保留 `SID::DOMAIN\USER:PASSWORD` 的两个连续冒号。
6. 消息不包含 `faceId`，也没有独立协议版本字段。

旧格式 `AUTH_SUCCESS:DOMAIN\USER:PASSWORD` 不被接受；服务与 Credential Provider 必须使用同一版本安装。

## 典型认证序列

```text
CP                    Service
 |--- AUTH_REQUEST ---->|
 |<-- STATUS:... -------|  0..N 次
 |<-- AUTH_SUCCESS:... -|  成功终态
 |        或             |
 |<-- AUTH_TIMEOUT ------|  超时终态
 |<-- AUTH_ERROR:... ----|  其他失败终态
 |--- AUTH_ACK --------->|  已复制终态（2 秒截止）
```

终态消息后连接结束。CP 的后台线程用 I/O 完成事件等待消息，先擦除固定传输缓冲区并发送 `AUTH_ACK`，再交付终态回调；ACK 失败不丢弃已经收到的终态，服务在 2 秒截止后自行断开。服务端禁止用 `FlushFileBuffers` 或 `PeekNamedPipe` 猜测反向输出是否被消费。不要把管道读取移回 COM 主线程。

## 修改检查表

修改消息、缓冲区或认证字段时同时检查：

- `src/common/ipc_protocol.h/cpp`
- `src/service/FaceService.cpp`、`src/service/request_dispatcher.cpp`、`src/service/authentication_coordinator.cpp`
- `src/service/pipe_server.*`
- `src/provider/pipe_client.*`
- `src/provider/LockFaceCredential.*`
- `src/console/EnrollmentWizard.*`
- 本文及 `DEVELOPMENT.md` 的路由表

至少验证：当前格式解析、含冒号密码、空 UPN、旧格式拒绝、终态后断开、客户端中途断开、超长消息处理，以及日志中没有明文密码。
