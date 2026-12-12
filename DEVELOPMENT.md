# LockFace 代码导航

本文件只回答三件事：**改什么先看哪里、必须联查什么、最低怎么验证**。不要从头通读；入口或影响范围不明确时查任务路由，涉及模块边界或契约时再读对应文档。

> 代码、构建结果和验证结果是事实源。修改时同步修正本次改动涉及的文档事实，并简要记录其他发现的不一致。安装包清单与构建命令以 [`docs/BUILD.md`](docs/BUILD.md) 为准。

## 目录速查

| 要找的代码 | 目录 |
|---|---|
| Windows 服务与认证 worker、登录磁贴、注册程序 | [service](src/service/)、[provider](src/provider/)、[console](src/console/) |
| 共享基础库、相机与推理、凭据存储与录入协议 | [common](src/common/)、[vision](src/vision/)、[storage](src/storage/) |
| 注册页面及翻译 | [web](web/)，由 [Console 构建脚本](src/console/CMakeLists.txt) 合成并嵌入 |
| 安装器逻辑与 Vue 界面 | [internal](installer/LockFaceSetup/internal/)、[frontend](installer/LockFaceSetup/frontend/) |
| 自动化测试、相机实测与标定工具 | [tests](tests/)、[tools](tools/) |

## 使用方式

1. 已知入口且影响局部时直接检查代码；否则从任务路由定位。
2. 仅在相关边界不明确时打开模块文档，涉及线格式/磁盘格式时打开对应契约。
3. 代码修改后执行受影响路径的必要验证；纯文档修改检查事实与链接即可。

能从代码直接搜索出的类声明、状态文本、JS 方法清单和源码行号不在此复制。

<a id="sec-task-routing"></a>
## 任务路由

| 改动目标 | 代码入口 | 联查文档 | 最低验证 |
|---|---|---|---|
| 中英文界面、语言选择、提示文案 | `web/locales/`、安装器 `frontend/src/locales/`、`src/common/ui_language.h` / `ui_messages.inc`、安装器 `internal/ui_language.go` / `ui_messages.json` | [`localization.md`](docs/modules/localization.md) | `node tests/i18n/check.cjs` + 注册页面回归；对应 C++ 构建、Go 测试和前端构建 |
| 认证循环、活体、识别、超时 | `src/service/authentication_coordinator.cpp`、`src/service/auth_pipeline.*`、`src/service/auth_worker*`、`src/vision/onnx_models.*` | [`face-service.md`](docs/modules/face-service.md)、[`auth-worker-ipc.md`](docs/contracts/auth-worker-ipc.md) | Release 构建 + `AuthWorkerProtocolTest` + `ModelIntegrityTest` + `LivenessTimingTest` + `AuthPipelineTest` + 锁屏 |
| 认证总时限、锁屏超时与迟到终态 | `src/common/ipc_protocol.h`、`src/service/authentication_coordinator.cpp`、`auth_worker_client.*`、`auth_pipeline.*`、`src/provider/LockFaceCredential.*`、`pipe_client.*` | [`ipc.md`](docs/contracts/ipc.md)、[`auth-worker-ipc.md`](docs/contracts/auth-worker-ipc.md)、[`windows-clients.md`](docs/modules/windows-clients.md) | 三端 Release 构建 + `AuthPipelineTest` + `IpcProtocolTest` + 锁屏；5 秒共用预算不得按阶段重置 |
| worker 启动、私有 IPC、Job/超时 | `src/service/authentication_residency.*`、`src/service/auth_worker_client.*`、`auth_worker_protocol.*`、`main.cpp` | [`auth-worker-ipc.md`](docs/contracts/auth-worker-ipc.md) | `AuthWorkerProtocolTest` + `AuthenticationResidencyTest` + 进程/Job 故障注入 |
| 曝光与增益调节 | `src/vision/face_gain_tune.h`、`src/vision/tune_state.*`、`src/service/auth_pipeline.cpp`、`src/console/preview_exposure.*` | [`face-service.md`](docs/modules/face-service.md) | Service/Console Release 构建 + `FaceGainTuneTest` + `AuthPipelineTest`；曝光响应与环境切换实测见模块文档 |
| 相机生命周期、供帧与断流 | `src/vision/webcam_capture_dshow.*`、`src/service/auth_worker.cpp`、`src/service/auth_frame_preparation.*`、`src/service/auth_frame_stream.*`、`src/service/auth_pipeline.*` | [`face-service.md`](docs/modules/face-service.md)、[`auth-worker-ipc.md`](docs/contracts/auth-worker-ipc.md) | Service/Console Release 构建 + `CameraLifecycleTest` + `AuthPipelineTest`；Session 0 与锁屏实测见模块文档，专项命令见 [`BUILD.md`](docs/BUILD.md) |
| IPC 字段、终态、缓冲区、ACK/取消 | `src/common/ipc_protocol.*`、`src/service/pipe_server.*`、`src/provider/pipe_client.*`、`src/console/service_client.*` | [`ipc.md`](docs/contracts/ipc.md) | 三端构建 + `IpcProtocolTest` + `EnrollmentSupportTest` + 断开/超长消息 |
| 人脸匹配、多人脸、`users.dat` | `src/storage/credential_store.*`、`src/storage/enrollment_protocol.*`、`src/service/enrollment_manager.*`、`src/service/credential_repository.*`、`src/console/EnrollmentWizard.*`、`src/console/enrollment_templates.*`、`src/console/enrollment_accounts.*`、`src/provider/LockFaceProvider.cpp`（header） | [`users-dat.md`](docs/contracts/users-dat.md) | `CredentialStoreTest` + 保存/重载/匹配 |
| 锁屏磁贴、输入触发、COM、LSA、卡死 | `src/provider/LockFaceCredential.*`、`src/provider/input_trigger_policy.h`、`src/provider/waiting_prompt_policy.h`、`src/provider/auth_interaction_policy.h`、`src/provider/LockFaceProvider.*`、`src/provider/pipe_client.*` | [`windows-clients.md`](docs/modules/windows-clients.md)；消息问题再读 IPC 契约 | Release 构建 + `CredentialSerializationTest` + `CredentialDomainRoutingTest` + `CredentialConcurrencyTest` + 锁屏登录/解锁 |
| 注册、人脸管理、预览与 WebView2 | `src/console/EnrollmentWizard.*`、`src/console/enrollment_capture.*`、`src/console/WebviewHost.*`、`src/console/preview_frame_encoder.*`、`web/index.html.in`、`web/js/`、`web/styles.css` | [`windows-clients.md`](docs/modules/windows-clients.md)；落盘变化再读 users.dat 契约 | Console Release 构建 + `EnrollmentSupportTest` + `node tests/enrollment_ui/capture_flow_test.cjs` + 管理员 GUI；共享相机或推理改动同时验证 Service |
| 撤回同意、删除与备份清理 | `web/js/consent.js`、`privacy_withdrawal.*`、`WebviewHost.cpp`、`enrollment_accounts.*`、`service_client.*`、`src/service/request_dispatcher.cpp`、`src/service/credential_repository.cpp`、`src/storage/credential_store.*` | [`users-dat.md`](docs/contracts/users-dat.md)、[`ipc.md`](docs/contracts/ipc.md)、Windows 客户端/服务模块 | 三端 Release + `CredentialStoreTest` + `EnrollmentSupportTest` + `IpcProtocolTest` + 页面回归；GUI 撤回后锁屏不可再匹配 |
| 隐私说明、安装阅读确认与人脸授权文案 | `docs/legal/privacy-notice.txt`、`web/index.html.in`、`installer/LockFaceSetup/frontend/src/App.vue`、`internal/consent.go` | Windows 客户端/安装器模块、[`docs/BUILD.md`](docs/BUILD.md) | 文书版本及随包副本核对 + Console Release + 页面回归 + 安装器 `go test ./...` 和前端构建；不把未实现能力写成承诺 |
| 注册端账户识别、密码验证 | `src/console/session_identity.*`；记录更新在 `src/console/enrollment_accounts.*` | [`windows-clients.md`](docs/modules/windows-clients.md#账号身份) | Console Release 构建 + `EnrollmentSupportTest` + 本地/MSA/AD 管理员 GUI |
| 注册端服务控制通信、配置保存状态、日志查看 | `src/console/service_client.*`、`src/console/EnrollmentWizard.*`、`web/js/settings.js`、`src/console/log_viewer.*` | [`ipc.md`](docs/contracts/ipc.md)、[`windows-clients.md`](docs/modules/windows-clients.md) | Console Release 构建 + `EnrollmentSupportTest` + `IpcProtocolTest` + 页面回归 |
| DataPath、日志、配置 | `src/common/data_path.*`、`src/service/FaceService.cpp`、`src/provider/dllmain.cpp`、`src/provider/LockFaceProvider.cpp`、`src/console/main.cpp`、`src/console/EnrollmentWizard.cpp`、`installer/LockFaceSetup/app.go`、`installer/LockFaceSetup/internal/com.go`、`installer/LockFaceSetup/internal/security.go` | 本文“路径与配置” | 三个 C++ 组件 + 安装器均检查 |
| 安装、卸载、ACL、部署资源 | `installer/LockFaceSetup/app.go`、`installer/LockFaceSetup/internal/install.go`、`internal/deployment.go`、`internal/install_state.go`、`installer/LockFaceSetup/resources/` | [`installer.md`](docs/modules/installer.md)、[`docs/BUILD.md`](docs/BUILD.md) | 在 Setup 目录 `go test ./...` + 资源白名单 |
| 只构建安装包 | `scripts/build_installer.ps1` | [`docs/BUILD.md`](docs/BUILD.md) | 运行完整脚本；只构建产品组件、卸载器及安装器，不构建或运行测试/诊断程序 |
| 安装器 Vue 前端 | `installer/LockFaceSetup/frontend/src/` | [`installer.md`](docs/modules/installer.md) | 在 `frontend/` 运行 `npm run build` |
| 第三方声明、模型许可、安装器许可查看 | `scripts/update_third_party_notices.ps1`、`scripts/stage_licenses.ps1`、`THIRD_PARTY_NOTICES.txt`、`third_party/MODEL_LICENSES.txt`、`docs/model-licenses.md`、`frontend/src/App.vue` | [`docs/BUILD.md`](docs/BUILD.md)、[`third_party/MODEL_LICENSES.txt`](third_party/MODEL_LICENSES.txt)、[`model-licenses.md`](docs/model-licenses.md) | 安装器 `go test ./...` + 前端构建；核对载荷/前端三份声明及 slim 卸载 |
| 模型替换、量化、阈值 | `src/service/FaceService.cpp`、`installer/LockFaceSetup/internal/extract.go`、`scripts/download_models.ps1`、`tools/threshold_calibration/` | [`face-service.md`](docs/modules/face-service.md)、[历史阈值标定](docs/work/completed/threshold-calibration.md) | 标定 + hash/大小同步 + Go 测试 |

无硬件自动化回归统一执行 `cmake --build build --config Release --target check --parallel 1`；目标会先构建再运行自动化测试，不能替代相机、GUI 和锁屏实测。

## 运行期架构

运行期边界以 [`AGENTS.md`](AGENTS.md) 为准：服务是命名管道服务端，Credential Provider 是 LogonUI 内 DLL，Enrollment 是独立 GUI；安装器非常驻且不参与 IPC。

## 关键文件索引

### `src/common/`

| 文件 | 作用 | 隐蔽约束 |
|---|---|---|
| `ipc_protocol.*` | 消息常量、认证结果解析/构造 | 改字段要同步所有读写端 |
| `data_path.*` | 服务端安全路径解析 | 仅服务端使用白名单 |
| `config_util.*` | `AppConfig` JSON + 注册表回退 | `CONFIG_RELOAD` 热加载 |
| `logger.*` | 每进程文件日志 + 环形缓冲 | 打开失败会静默丢弃文件日志 |
| `dpapi_util.*` | 当前身份作用域 DPAPI | 生产密码由 SYSTEM 服务加密；不抵抗 SYSTEM 或整盘离线攻击 |
| `secure_clear.h` | 敏感内存清零 | 所有密码退出路径都要使用 |
| `frame_image.h` | RGB 图像/裁剪/缩放 | 当前无 dlib |
| `sha256_util.*` | 模型完整性校验 | 换模型要同步多处 hash |

### 产品模块

- 服务生命周期、认证顺序、相机与阈值：[`docs/modules/face-service.md`](docs/modules/face-service.md)
- Credential Provider、Enrollment、WebView2：[`docs/modules/windows-clients.md`](docs/modules/windows-clients.md)
- 安装/卸载与 ACL 生命周期：[`docs/modules/installer.md`](docs/modules/installer.md)
- 安装包载荷白名单（唯一事实源）：[`docs/BUILD.md`](docs/BUILD.md)
- 命名管道线格式：[`docs/contracts/ipc.md`](docs/contracts/ipc.md)
- 父服务/认证 worker 私有线格式：[`docs/contracts/auth-worker-ipc.md`](docs/contracts/auth-worker-ipc.md)
- `users.dat` V8（SYSTEM DPAPI 保护身份与模板；服务启动升级 V6/V7 主库及备份，保留 SFace 人脸；V4/V5 停用重录）：[`docs/contracts/users-dat.md`](docs/contracts/users-dat.md)

<a id="sec-paths"></a>
## 路径与配置

默认安装器把 `InstallPath` 和 `DataPath` 都写为安装目录，通常是 `C:\Program Files\LockFace`：

```text
<DataPath>/
├── camera_tune.state  # 曝光/增益及可选模式，可包含尚未落带的调节进度
├── data/config.json
├── data/users.dat
├── data/users.dat.withdraw.<SID>  # 服务已接受的撤回待办；不随恢复文件清理
├── log/service.log
├── log/auth_worker.log
├── log/credential_provider.log
├── log/console.log
└── models/*.onnx
```

ProgramData 不是默认生产位置。

| 组件 | 路径行为 |
|---|---|
| Credential Provider | 直接读 DataPath；空值回退 `%ProgramData%\LockFace` |
| Enrollment | 直接读 DataPath；空值回退 `%ProgramData%\LockFace` |
| 服务（生产 EXE） | 按 EXE 目录所有者和 DACL 判定，不限盘符；`ResolveSecureDataDir` 只信 EXE 目录，异常重定向 fail-closed |
| 服务（EXE 位于开发目录） | DataPath → 空值时 ProgramData；候选必须在开发白名单 |

改路径逻辑时必须同时检查三个组件和安装器注册表/ACL，不能只改 `src/common/data_path.cpp`。

运行期目录 ACL 在 `src/common/acl_util.*`：低权限所有者直接拒绝，可信所有者才允许修复；`data\` 严格策略覆盖已有文件。专项验证用 `AclUtilTest`，分别在普通和提升权限进程中运行；普通进程明确跳过管理员创建/修复用例。服务开发构建目录例外见模块文档。

已知实现差异：`CredentialStore::GetDataDir()` 在调用方未设置目录时仍回退到旧 `%ProgramData%\FaceLogin`；当前服务和注册程序入口均显式设置 DataPath，因此生产入口不走此回退。修改存储路径时需留意此历史回退。

配置字段事实源是 `src/common/config_util.h`;归一化逻辑在 `config_util.cpp`。认证阈值和实验依据只在服务模块与标定文档维护。

<a id="sec-models"></a>
## 模型与部署入口

模型已准备完成、普通开发不重新下载的规则只在 `AGENTS.md` 维护。模型角色、推理和阈值见 [`face-service.md`](docs/modules/face-service.md)。**安装载荷白名单只以 [`docs/BUILD.md`](docs/BUILD.md) 为准**；[`installer.md`](docs/modules/installer.md) 只解释安装生命周期和 `embed.FS` 风险。

模型来源、转换记录、文件哈希及许可核查见 [`model-licenses.md`](docs/model-licenses.md)；安装器展示的简明许可说明见 [`third_party/MODEL_LICENSES.txt`](third_party/MODEL_LICENSES.txt)。项目代码 MIT 许可不覆盖预训练权重。
各模型的来源、许可、哈希与转换记录见 `third_party/models/`；部署要求见 [`docs/BUILD.md`](docs/BUILD.md)。
识别模型与旧库兼容性见 [`users-dat.md`](docs/contracts/users-dat.md)，推理和学习限制见 [`face-service.md`](docs/modules/face-service.md)；模型变更前核对这两处。

## 文档地图

- 构建与打包：[`docs/BUILD.md`](docs/BUILD.md)
- 产品/安全设计：[`docs/design/overview.md`](docs/design/overview.md)
- 本地开发规范：[`docs/design/development.md`](docs/design/development.md)
- 运维与排障：[`docs/operations/operations.md`](docs/operations/operations.md)
- 契约与模块文档：[`docs/contracts/`](docs/contracts/) 与 [`docs/modules/`](docs/modules/)
- 阶段性工作记录（按进行中/已完成分类）：[`docs/work/README.md`](docs/work/README.md)

## 文档维护规则

- 只在本索引记录跨模块关系和入口，不复制可搜索的实现清单。
- 线格式/磁盘格式只在 `docs/contracts/` 维护。
- 模块生命周期和设计约束只在 `docs/modules/` 维护。
- 路径、协议、模型、部署清单、CLSID、配置或 `users.dat` 变化时，同一任务同步受影响文档。
- 临时构建/下载产物任务结束即清理；正式 `build/` 目录除外。
