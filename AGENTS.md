# LockFace — Agent Guide

本文件只记录跨模块的稳定约束和不易从代码中看出的注意事项。任务入口与验证命令见 [`DEVELOPMENT.md`](DEVELOPMENT.md)；IPC、存储格式、模块生命周期和构建资源清单分别以 [`docs/contracts/`](docs/contracts/)、[`docs/modules/`](docs/modules/) 和 [`docs/BUILD.md`](docs/BUILD.md) 为准。文档与实现冲突时，以代码和实际构建、验证结果为准；修正本次改动涉及的文档事实，并简要记录其他发现的不一致。

## 工作原则

1. 从需求和问题本身出发。只有当歧义会影响目标、验收或不可逆操作时才提问；可逆的实现细节自行判断。
2. 目标明确但路径不是最短时，指出更直接的做法。
3. 查明足以解释并修复问题的原因，优先做最小完整修复；扩大范围要有直接证据。
4. 汇报结论和影响决策的信息。

## Git 提交

提交信息统一使用 `type(scope): 描述` 格式。

## 项目与目录

LockFace 是 Windows x64 桌面应用，核心为 C++20，安装器使用 Go/Wails 和 TypeScript/Vue，注册界面使用内嵌 HTML/CSS/JavaScript。机器可见标识统一使用 LockFace；卸载器和开发注销脚本只清理 LockFace，不处理旧 FaceLogin 注册表项和目录。源码内部前缀（命名空间 `facelogin::`、日志宏 `FACELOGIN_*`、CMake 函数与静态库目标 `facelogin_*`）保留历史命名。

| 目录 | 用途 |
|---|---|
| `src/service/` | Windows 服务与认证 worker |
| `src/provider/` | 由 LogonUI 加载的 Credential Provider COM DLL |
| `src/console/` | WebView2 注册程序的原生宿主与采集逻辑 |
| `web/` | 注册页面、脚本、样式与双语资源 |
| `src/common/` | 服务、凭据提供器和注册程序共享库 |
| `src/vision/` | 服务与注册程序共用的相机采集、推理、对齐和曝光控制 |
| `src/storage/` | 服务端凭据数据库读写与匹配、独立的共享录入协议 |
| `installer/LockFaceSetup/` | Go/Wails 安装器；`resources/` 是嵌入载荷镜像 |
| `assets/`、`scripts/` | 图像与模型资源、模型和开发辅助脚本 |
| `tests/` | 原生自动化测试、注册页面回归与双语检查 |
| `tools/` | 摄像头实测、离线分析与标定工具 |
| `third_party/` | WebView2 SDK、依赖来源与模型说明 |
| `docs/` | 构建、契约、模块、设计与运维文档 |
| `build/` | CMake 构建输出 |

## 构建、资源与模型

- 构建、依赖和打包流程以 [`docs/BUILD.md`](docs/BUILD.md) 为准。优先使用 `scripts/build_installer.ps1`；版本同步使用 `scripts/bump_version.ps1`。
- `installer/LockFaceSetup/resources/` 是打包载荷镜像，其中二进制和模型按文件类型被 Git 忽略。打包脚本按白名单复制和清理资源；运行时 DLL、CRT 与载荷清单见 [`docs/BUILD.md`](docs/BUILD.md)。
- 完整安装器嵌入由 `resources/` 生成的 `payload.zip`，打包前按白名单清除意外残留；slim 卸载器不嵌入载荷。`tools/` 中的离线工具不属于安装载荷。
- 注册页面修改 `web/index.html.in`、`web/styles.css` 和 `web/js/` 下的 JS 模块（`src/console/CMakeLists.txt` 的 `ENROLLMENT_JS_SOURCES` 即拼接与依赖顺序，新增模块只需加进该列表，`tests/enrollment_ui/capture_flow_test.cjs` 运行时解析它）；CMake 合成并嵌入页面，不编辑 `build/src/console/index.html`。构建与验证见 [`docs/BUILD.md`](docs/BUILD.md)。
- 不编辑 `installer/LockFaceSetup/frontend/wailsjs/` 下的生成绑定；通过 Wails 命令重新生成。
- 普通构建和打包复用现有模型文件，不重复下载或量化。只有新克隆缺模型、哈希校验失败或任务明确要求升级时，才运行模型下载脚本。模型来源、哈希和转换规则见 `third_party/models/` 与 [`DEVELOPMENT.md`](DEVELOPMENT.md#sec-models)。
- 依赖或模型变更时，同步更新适用的许可、来源记录和随包声明；事实源及更新脚本见 `docs/BUILD.md`、`third_party/sources.json`。

## 架构边界与易踩坑

- 运行期由 LogonUI、`LockFaceService.exe` 和 `LockFaceConsole.exe` 协作。Credential Provider 与注册程序通过本地命名管道和服务通信；服务与认证 worker 使用私有继承管道。协议细节见 [`docs/contracts/ipc.md`](docs/contracts/ipc.md) 和 [`docs/contracts/auth-worker-ipc.md`](docs/contracts/auth-worker-ipc.md)。项目不使用网络 API，也不监听 TCP 端口。
- 修改认证计时时联查锁屏端、父服务和 worker 的截止时间；一次认证共用 5 秒预算，模型等待、相机准备及曝光调节都计入，阶段切换不重新计时。帧新鲜度和断流处理规则见 IPC 契约和服务模块文档。
- 服务父进程管理公共管道和凭据存储；认证 worker 持有推理模型。锁屏预载阶段禁止打开摄像头，认证开始后才激活设备。配置了 `DevicePath` 时必须使用指定设备；找不到设备就失败，不得静默切换到其他摄像头。生命周期细节见 [`docs/modules/face-service.md`](docs/modules/face-service.md)。
- `DataPath` 默认指向安装目录，ProgramData 仅作回退。服务按 EXE 目录所有者与 DACL 判定生产模式，不按盘符；运行期目录权限处理拒绝低权限所有者，不能只改 DACL 后视为安全。服务、Credential Provider 和注册程序的路径校验逻辑不同；修改路径处理时要检查三个组件。入口见 [`DEVELOPMENT.md`](DEVELOPMENT.md#sec-paths)。
- 服务 worker 使用 MTA；Credential Provider 和 WebView2 注册界面使用 Apartment 线程。DirectShow 必须复用当前线程已初始化的 COM 公寓；只有在同一线程初始化 COM 的代码才能调用 `CoUninitialize`。注册端线程归属与生命周期见 [`docs/modules/windows-clients.md`](docs/modules/windows-clients.md)。
- 公共管道、worker 管道和 `users.dat` 格式以 `docs/contracts/` 中的契约文档为准。不要在本文件复制字段表或字节布局。
- 修改隐私撤回或删除时，联查 `docs/modules/windows-clients.md`、`docs/contracts/users-dat.md` 和 `docs/contracts/ipc.md`：客户端待办与服务端认证禁用须跨重启保留，服务先持久接受撤回再删除并自动重试；完成以服务删除及同意记录清理为准；旧备份、临时文件和过期写库快照不得恢复已删数据。
- `users.dat` 当前格式和模型标识见 [`docs/contracts/users-dat.md`](docs/contracts/users-dat.md)。格式、识别模型或模型标识变更可能影响现有录入，实施前先核对契约和迁移行为；多角度记录分别保存，不跨角度平均嵌入。
- Credential Provider CLSID 同时出现在 `src/provider/resource.h`、`src/provider/dllmain.cpp`、`src/provider/LockFaceProvider.cpp`、`installer/LockFaceSetup/internal/com.go`、`scripts/unregister_dev.bat` 和 `docs/modules/windows-clients.md`（共 6 处）；前四处由安装器的跨语言一致性测试钉住，改动时全部同步。

## 编码与安全约束

- 仅支持 Windows x64。C++ 使用 `/utf-8`；不要依赖本机默认代码页。
- 按现有同步方式保护共享状态：Win32 临界区、原子变量和事件。各模块的线程归属和锁约束见对应模块文档。
- 函数以 `bool` 返回成功状态，详细错误通过 `FACELOGIN_ERROR` 记录；不用异常做控制流。
- 密码保存在 `std::wstring` 中，所有退出路径都要清零；日志绝不记录密码。密码由 SYSTEM 服务使用用户作用域 DPAPI 保护；注册端通过已验证服务身份的加密专用 IPC 获取密文。身份与人脸模板也由父服务使用 SYSTEM 用户作用域 DPAPI 保护；注册端不得直接加载或保存数据库，管理 IPC 只返回元数据。模板按认证轮次恢复、结束清零；主库及备份的版本校验规则见 `docs/contracts/users-dat.md`。
- 处理 MSA 账户时，UPN 解析和当前进程令牌回退行为见 [`docs/modules/windows-clients.md`](docs/modules/windows-clients.md#账号身份)。无密码 MSA 账户必须被检测并阻止。
- 安装器是 Go 项目，安装与卸载逻辑放在 `installer/LockFaceSetup/internal/`，参见 [`docs/modules/installer.md`](docs/modules/installer.md)。
- 一次性验证和下载中间产物在任务结束时清理；正式 `build/` 输出保留。

## 验证与文档同步

- 修改用户可见文案时同步补齐简体中文和英文；语言规则、文案入口与检查见 [`docs/modules/localization.md`](docs/modules/localization.md)。已有角度标签是持久化数据，显示翻译不能改变其保存值或补录判断。

- 代码改动至少运行对应模块的构建或静态检查。安装器改动运行 `go test ./...`；前端改动运行 `npm run build`，命令目录和其他验证入口见 [`docs/BUILD.md`](docs/BUILD.md)。
- 认证、相机和 Credential Provider 路径若未由自动化覆盖，交付时说明是否执行 GUI 或锁屏实测；未执行时说明原因。
- 若改动影响路径、协议、模型、部署资源、CLSID、配置或 `users.dat` 格式，同步更新相关契约/模块文档；仅在稳定约束或导航入口变化时更新 `AGENTS.md`、`DEVELOPMENT.md`。

## 参考文档

- [`DEVELOPMENT.md`](DEVELOPMENT.md)：任务路由、入口文件和验证命令。
- [`docs/contracts/`](docs/contracts/)：公共 IPC、worker IPC 与 `users.dat` 契约。
- [`docs/modules/`](docs/modules/)：服务、Windows 客户端与安装器生命周期和边界。
- [`docs/BUILD.md`](docs/BUILD.md)：构建、打包、资源与许可声明。
- [`docs/design/overview.md`](docs/design/overview.md)、[`docs/design/development.md`](docs/design/development.md)：架构、安全与开发约定。
- [`docs/operations/operations.md`](docs/operations/operations.md)：系统要求与故障排查。
- [`docs/work/README.md`](docs/work/README.md)：进行中与已完成的阶段性工作记录。
