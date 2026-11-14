# LockFace 代码导航

本文件只回答三件事：**改什么先看哪里、必须联查什么、最低怎么验证**。不要从头通读；入口或影响范围不明确时查任务路由，涉及模块边界或契约时再读对应文档。

> 代码、构建结果和验证结果是事实源。修改时同步修正本次改动涉及的文档事实，并简要记录其他发现的不一致。安装包清单与构建命令以 [`docs/BUILD.md`](docs/BUILD.md) 为准。

## 使用方式

1. 已知入口且影响局部时直接检查代码；否则从任务路由定位。
2. 仅在相关边界不明确时打开模块文档，涉及线格式/磁盘格式时打开对应契约。
3. 代码修改后执行受影响路径的必要验证；纯文档修改检查事实与链接即可。

能从代码直接搜索出的类声明、状态文本、JS 方法清单和源码行号不在此复制。

<a id="sec-task-routing"></a>
## 任务路由

| 改动目标 | 代码入口 | 联查文档 | 最低验证 |
|---|---|---|---|
| 中英文界面、语言选择、提示文案 | `enrollment_app/locales/`、安装器 `frontend/src/locales/`、`common/ui_language.h` / `ui_messages.inc`、安装器 `internal/ui_language.go` / `ui_messages.json` | [`localization.md`](docs/modules/localization.md) | `node tools/i18n/check.cjs` + 注册页面回归；对应 C++ 构建、Go 测试和前端构建 |
| 认证循环、活体、识别、超时 | `face_service/FaceService.cpp`、`face_service/auth_pipeline.*`、`face_service/auth_worker*`、`vision/onnx_models.*` | [`face-service.md`](docs/modules/face-service.md)、[`auth-worker-ipc.md`](docs/contracts/auth-worker-ipc.md) | Release 构建 + `AuthWorkerProtocolTest` + `ModelIntegrityTest` + `LivenessTimingTest` + `AuthPipelineTest` + 锁屏 |
| 认证总时限、锁屏超时与迟到终态 | `common/ipc_protocol.h`、`face_service/FaceService.cpp`、`auth_worker_client.*`、`auth_pipeline.*`、`credential_provider/LockFaceCredential.*`、`pipe_client.*` | [`ipc.md`](docs/contracts/ipc.md)、[`auth-worker-ipc.md`](docs/contracts/auth-worker-ipc.md)、[`windows-clients.md`](docs/modules/windows-clients.md) | 三端 Release 构建 + `AuthPipelineTest` + `IpcProtocolTest` + 锁屏；5 秒共用预算不得按阶段重置 |
| worker 启动、私有 IPC、Job/超时 | `face_service/authentication_residency.*`、`face_service/auth_worker_client.*`、`auth_worker_protocol.*`、`main.cpp` | [`auth-worker-ipc.md`](docs/contracts/auth-worker-ipc.md) | `AuthWorkerProtocolTest` + `AuthenticationResidencyTest` + 进程/Job 故障注入 |
| 曝光/增益调节、无脸过曝/暗光恢复、首绑前迟到纠正与参数重放 | `vision/face_gain_tune.h`、`vision/tune_state.*`、`face_service/auth_pipeline.cpp`、`enrollment_app/preview_exposure.*` | [`face-service.md`](docs/modules/face-service.md) | Service/Console Release 构建 + `FaceGainTuneTest` + `AuthPipelineTest` + `ExposureResponseProbe` 实测响应 + 暗处连续锁屏（含暗光首脸迟到入场）/暗转亮及预览 |
| 摄像头/Session 0 | `vision/webcam_capture_dshow.*`、`face_service/auth_worker.cpp` | [`face-service.md`](docs/modules/face-service.md) | `CameraLifecycleTest` child 100 轮 + 服务 Session 0 |
| 锁屏认证中途断流提示、旧帧与短暂缺帧 | `face_service/auth_pipeline.*`、`auth_frame_preparation.cpp`、`auth_frame_stream.*`、`common/ui_messages.inc` | [`face-service.md`](docs/modules/face-service.md)、公共/worker IPC 契约、Windows 客户端模块 | Service/CP/Console Release + `AuthPipelineTest --camera-stall` 和完整测试 + `CredentialConcurrencyTest` + IPC/worker 协议测试 + 锁屏插拔/重试 |
| 稳定预热帧复用、帧采集节奏 | `face_service/auth_pipeline.cpp`、`face_service/auth_frame_preparation.*`、`face_service/auth_frame_stream.*`、`vision/webcam_capture_dshow.*`、`tools/auth_pipeline/`、`tools/camera_lifecycle/` | [`face-service.md`](docs/modules/face-service.md)、[优化记录](docs/work/completed/unlock-performance.md) | Service/Console Release + `AuthPipelineTest --warmup-seed` + 完整 `AuthPipelineTest` + 指定设备 child 100 轮；桌面对照不能替代锁屏 |
| IPC 字段、终态、缓冲区、ACK/取消 | `common/ipc_protocol.*`、`face_service/pipe_server.*`、`credential_provider/pipe_client.*`、`enrollment_app/service_client.*` | [`ipc.md`](docs/contracts/ipc.md) | 三端构建 + `IpcProtocolTest` + `EnrollmentSupportTest` + 断开/超长消息 |
| 人脸匹配、多人脸、`users.dat` | `storage/credential_store.*`、`storage/enrollment_protocol.*`、`enrollment_app/EnrollmentWizard.*`、`enrollment_app/enrollment_templates.*`、`enrollment_app/enrollment_accounts.*`、`credential_provider/LockFaceProvider.cpp`（header） | [`users-dat.md`](docs/contracts/users-dat.md) | `CredentialStoreTest` + 保存/重载/匹配 |
| 锁屏磁贴、输入触发、COM、LSA、卡死 | `credential_provider/LockFaceCredential.*`、`credential_provider/input_trigger_policy.h`、`credential_provider/waiting_prompt_policy.h`、`credential_provider/auth_interaction_policy.h`、`credential_provider/LockFaceProvider.*`、`credential_provider/pipe_client.*` | [`windows-clients.md`](docs/modules/windows-clients.md)；消息问题再读 IPC 契约 | Release 构建 + `CredentialSerializationTest` + `CredentialDomainRoutingTest` + `CredentialConcurrencyTest` + 锁屏登录/解锁 |
| 注册、人脸管理、WebView2 | `enrollment_app/EnrollmentWizard.*`、`enrollment_app/enrollment_capture.*`、`enrollment_app/enrollment_capture_health.h`、`enrollment_app/WebviewHost.*`、`enrollment_app/index.html.in`、`enrollment_app/js/` 下 JS 模块（`ui_common`/`preview`/`capture_ui`/`navigation`/`consent`/`settings`/`faces`/`account_refresh`/`enroll_save`/`logs`/`app_main`，另加 `capture_flow.js`）、`enrollment_app/styles.css` | [`windows-clients.md`](docs/modules/windows-clients.md)；落盘变化再读 users.dat 契约 | Console Release 构建 + `EnrollmentSupportTest`（断流计时、人脸管理落盘结果）+ `node tools/enrollment_ui/capture_flow_test.cjs` + 管理员 GUI |
| 注册预览 CPU 占用、重复帧、断流提示与重连、重绘与模型复用 | `enrollment_app/EnrollmentWizard.cpp`、`enrollment_app/WebviewHost.cpp`、`enrollment_app/js/preview.js`、`enrollment_app/preview_frame_encoder.*`、`vision/webcam_capture_dshow.*`、`vision/onnx_models.*` | [`windows-clients.md`](docs/modules/windows-clients.md) | Console Release 构建 + `EnrollmentSupportTest`（含 WIC JPEG 颜色/尺寸）+ 页面回归（含断流/重连、版本传输与 DPI/布局）+ 管理员 GUI；共享相机/推理改动再构建 Service，性能改动做 CPU 前后对照；模型维持 CPU 推理 |
| 撤回同意、删除与备份清理 | `enrollment_app/js/consent.js`、`privacy_withdrawal.*`、`WebviewHost.cpp`、`enrollment_accounts.*`、`service_client.*`、`face_service/FaceService.cpp`、`storage/credential_store.*` | [`users-dat.md`](docs/contracts/users-dat.md)、[`ipc.md`](docs/contracts/ipc.md)、Windows 客户端/服务模块 | 三端 Release + `CredentialStoreTest` + `EnrollmentSupportTest` + `IpcProtocolTest` + 页面回归；GUI 撤回后锁屏不可再匹配 |
| 隐私说明、安装阅读确认与人脸授权文案 | `docs/legal/privacy-notice.txt`、`enrollment_app/index.html.in`、`installer/LockFaceSetup/frontend/src/App.vue`、`internal/consent.go` | Windows 客户端/安装器模块、[`docs/BUILD.md`](docs/BUILD.md) | 文书版本及随包副本核对 + Console Release + 页面回归 + 安装器 `go test ./...` 和前端构建；不把未实现能力写成承诺 |
| 注册端账户识别、密码验证 | `enrollment_app/session_identity.*`；记录更新在 `enrollment_app/enrollment_accounts.*` | [`windows-clients.md`](docs/modules/windows-clients.md#账号身份) | Console Release 构建 + `EnrollmentSupportTest` + 本地/MSA/AD 管理员 GUI |
| 注册端服务控制通信、配置保存状态、日志查看 | `enrollment_app/service_client.*`、`enrollment_app/EnrollmentWizard.*`、`enrollment_app/js/settings.js`、`enrollment_app/log_viewer.*` | [`ipc.md`](docs/contracts/ipc.md)、[`windows-clients.md`](docs/modules/windows-clients.md) | Console Release 构建 + `EnrollmentSupportTest` + `IpcProtocolTest` + 页面回归 |
| DataPath、日志、配置 | `common/data_path.*`、`face_service/FaceService.cpp`、`credential_provider/dllmain.cpp`、`credential_provider/LockFaceProvider.cpp`、`enrollment_app/main.cpp`、`enrollment_app/EnrollmentWizard.cpp`、`installer/LockFaceSetup/app.go`、`installer/LockFaceSetup/internal/com.go`、`installer/LockFaceSetup/internal/security.go` | 本文“路径与配置” | 三个 C++ 组件 + 安装器均检查 |
| 安装、卸载、ACL、部署资源 | `installer/LockFaceSetup/app.go`、`installer/LockFaceSetup/internal/`、`installer/LockFaceSetup/resources/` | [`installer.md`](docs/modules/installer.md)、[`docs/BUILD.md`](docs/BUILD.md) | 在 Setup 目录 `go test ./...` + 资源白名单 |
| 只构建安装包 | `scripts/build_installer.ps1` | [`docs/BUILD.md`](docs/BUILD.md) | 运行完整脚本；只构建产品组件、卸载器及安装器，不构建或运行测试/诊断程序 |
| 安装器 Vue 前端 | `installer/LockFaceSetup/frontend/src/` | [`installer.md`](docs/modules/installer.md) | 在 `frontend/` 运行 `npm run build` |
| 第三方声明、模型许可、安装器许可查看 | `scripts/update_third_party_notices.ps1`、`scripts/stage_licenses.ps1`、`THIRD_PARTY_NOTICES.txt`、`third_party/MODEL_LICENSES.txt`、`docs/model-licenses.md`、`frontend/src/App.vue` | [`docs/BUILD.md`](docs/BUILD.md)、[`third_party/MODEL_LICENSES.txt`](third_party/MODEL_LICENSES.txt)、[`model-licenses.md`](docs/model-licenses.md) | 安装器 `go test ./...` + 前端构建；核对载荷/前端三份声明及 slim 卸载 |
| 模型替换、量化、阈值 | `face_service/FaceService.cpp`、`installer/LockFaceSetup/internal/extract.go`、`scripts/download_models.ps1`、`tools/threshold_calibration/` | [`face-service.md`](docs/modules/face-service.md)、[历史阈值标定](docs/work/completed/threshold-calibration.md) | 标定 + hash/大小同步 + Go 测试 |

无硬件自动化回归统一执行 `cmake --build build --config Release --target check --parallel 1`；目标会先构建再运行 15 个测试，不能替代相机、GUI 和锁屏实测。

## 运行期架构

曝光确认中断后的接续复核可先运行 `build/tools/auth_pipeline/Release/AuthPipelineTest.exe --tune-recovery`，覆盖固定场景连续重试及身份/PAD 拒绝、取消、断开、漂移和旧帧；此入口不能替代完整自动测试及真实相机、GUI 和锁屏验收。

曝光粗调过暗后回退、并在首绑前重复纠正的固定场景可运行 `build/tools/auth_pipeline/Release/AuthPipelineTest.exe --bright-fallback`；配合 `FaceGainTuneTest` 验证回退后增益细调及未确认/取消保护。此场景假定增益有效，真实设备无增益或增益无响应时仍须独立测量。

运行期边界以 [`AGENTS.md`](AGENTS.md) 为准：服务是命名管道服务端，Credential Provider 是 LogonUI 内 DLL，Enrollment 是独立 GUI；安装器非常驻且不参与 IPC。

## 关键文件索引

### `common/`

| 文件 | 作用 | 隐蔽约束 |
|---|---|---|
| `ipc_protocol.*` | 消息常量、认证结果解析/构造 | 改字段要同步所有读写端 |
| `data_path.*` | 服务端安全路径解析 | 白名单只被 face_service 使用 |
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

改路径逻辑时必须同时检查三个组件和安装器注册表/ACL，不能只改 `common/data_path.cpp`。

运行期目录 ACL 在 `common/acl_util.*`：低权限所有者直接拒绝，可信所有者才允许修复；`data\` 严格策略覆盖已有文件。专项验证用 `AclUtilTest`，分别在普通和提升权限进程中运行；普通进程明确跳过管理员创建/修复用例。服务开发构建目录例外见模块文档。

已知实现差异：`CredentialStore::GetDataDir()` 在调用方未设置目录时仍回退到旧 `%ProgramData%\FaceLogin`；当前服务和注册程序入口均显式设置 DataPath，因此生产入口不走此回退。本次凭据保护改动未调整该历史路径。

配置字段事实源是 `common/config_util.h`;归一化逻辑在 `config_util.cpp`。认证阈值和实验依据只在服务模块与标定文档维护。

<a id="sec-models"></a>
## 模型与部署入口

模型已准备完成、普通开发不重新下载的规则只在 `AGENTS.md` 维护。模型角色、推理和阈值见 [`face-service.md`](docs/modules/face-service.md)。**安装载荷白名单只以 [`docs/BUILD.md`](docs/BUILD.md) 为准**；[`installer.md`](docs/modules/installer.md) 只解释安装生命周期和 `embed.FS` 风险。

模型来源、转换记录、文件哈希及许可核查见 [`model-licenses.md`](docs/model-licenses.md)；安装器展示的简明许可说明见 [`third_party/MODEL_LICENSES.txt`](third_party/MODEL_LICENSES.txt)。项目代码 MIT 许可不覆盖预训练权重。
检测权重的发布者许可与 DOCSAID 训练实现证据统一位于 [`third_party/models/scrfd-10g/`](third_party/models/scrfd-10g/provenance.json)，活体模型许可位于 `third_party/models/minifas/`；下载脚本固定原始发布版本及 SHA-256，交付模型字节未因许可补录改变。
当前识别为固定 OpenCV SFace 2021dec（128 维、FP32 权重/节点不变，导出已移除 174 个 initializer graph inputs）；来源、上游/运行哈希及转换记录在 `third_party/models/sface/`，转换入口 `scripts/normalize_sface_export.py`。R50 旧库切换至 V6 时须重录；本次导出规范化兼容已有 V6/SFC1，无需重录。学习暂关闭，切换期试用记录(已归档)见 [`SFace 试用记录`](docs/work/completed/sface-trial.md)。旧 R50 授权申请归档，不入包。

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
