> 当前识别模型、数据兼容要求和真实环境验收状态见 [SFace 试用记录](work/completed/sface-trial.md)。

# Build Guide

Windows x64 构建与打包入口。常规安装包使用 `scripts/build_installer.ps1`；只有需要单独构建组件或排查打包时，才按本页执行手动步骤。

## 前置条件

需要 Visual Studio C++ 工具、CMake、vcpkg、Go、Node.js 和 Wails CLI。vcpkg 首次配置会按根目录 `vcpkg.json` 安装依赖。CMake 配置时使用本机安装的 VS generator 与 vcpkg toolchain；generator 与现有 `build/` 缓存不一致时，先清理该目录。

```powershell
go install github.com/wailsapp/wails/v2/cmd/wails@latest
powershell -ExecutionPolicy Bypass -File scripts/restore_webview2.ps1
```

第二条命令仅在新克隆缺少被忽略的 `third_party/webview2/lib/WebView2LoaderStatic.lib` 时需要。

## C++ 构建

在仓库根目录配置并构建 Release。按本机 Visual Studio 版本选择已安装的 generator；CMake 不在 PATH 时用它的完整路径替换 `cmake`：

```powershell
cmake -B build -S . -G 'Visual Studio 18 2026' -DCMAKE_TOOLCHAIN_FILE='C:/vcpkg/scripts/buildsystems/vcpkg.cmake'
cmake --build build --config Release --parallel
```

默认构建生成 Service、Credential Provider 和 Console；`tools/` 下的诊断程序与 `tests/` 下的 C++ 测试目标需通过 `--target <target>` 显式构建。Console、正式模型和 Console 内许可查看器所需文件会直接复制到安装器资源目录。

主要输出：

| 目标 | 输出 |
|---|---|
| `LockFaceService` | `build/src/service/Release/LockFaceService.exe` |
| `LockFaceCredentialProvider` | `build/src/provider/Release/LockFaceCredentialProvider.dll` |
| `LockFaceConsole` | `installer/LockFaceSetup/resources/LockFaceConsole.exe` |

开发测试从根 CMake 单独构建。无硬件自动化回归使用统一入口：

```powershell
cmake --build build --config Release --target check --parallel 1
```

`check` 先构建再通过 CTest 运行 15 个自动化测试，失败返回非零。只重跑已构建测试可用 `ctest --test-dir build -C Release --output-on-failure -L automated`。相机探针、标定、GUI 与锁屏实测不纳入此目标；普通产品构建和安装器打包不会运行测试。

锁屏中途断流专项使用 `build/tests/auth_pipeline/Release/AuthPipelineTest.exe --camera-stall`，通过实际 pipeline 和推理替身验证重复/倒退序号、取帧失败在 200ms 看门狗后推送具体提示，120ms 短缺帧可恢复，以及更早的取消、断开和总截止时间不被改写。完整 `AuthPipelineTest` 还覆盖曝光恢复中的断流；`CredentialConcurrencyTest` 验证真实 CP 的状态推送、错误终态、中英文映射和迟到状态隔离。上述自动化不替代锁屏插拔设备和重新触发识别的实测。

`AclUtilTest` 覆盖所有者/DACL 策略、低权限预建目录拒绝和错误日志；需额外在提升权限终端运行 `build/tests/acl_util/Release/AclUtilTest.exe`，验证管理员创建、已有 `data\` 及主库/备份显式读取权限修复和幂等。普通进程明确跳过这些提升权限用例。


`AuthenticationResidencyTest` 直接运行生产驻留状态机，以确定性 worker 替身覆盖预载中解锁、使用期间解锁、重载版本确认及失败、重载中解锁、加载失败重试、截止时间、worker 提前退出、终态补建策略和停止期间引用释放。测试不创建真实子进程或打开相机，不能替代进程/Job 故障注入及 Session 0 验收。

服务和注册程序通过静态库复用共享实现：`src/vision/` 提供 `facelogin_camera`（DirectShow）与 `facelogin_inference`（ONNX Runtime），`src/storage/` 提供共享编解码库 `facelogin_enrollment_protocol`。凭据存储库 `facelogin_credential_store` 仅由服务和测试链接，录入操作在 `src/service/enrollment_manager.cpp` 执行。曝光状态文件读写由独立的 `facelogin_tune_state` 静态库提供，不依赖相机或推理。消费方链接目标即可获得头文件和传递依赖，不再把这些 `.cpp` 加入各自源码清单。相机诊断程序只链接相机库；`AuthPipelineTest` 保留确定性推理替身，不链接真实推理实现。Credential Provider 通过 `src/common/credential_header.h` 校验公开头部，继续使用自己的静态 CRT 构建。

凭据序列化可用 `CredentialSerializationTest` 和 `CredentialDomainRoutingTest` 两个目标验证。前者调用实际 Windows 凭据打包 API 并检查认证包、结构偏移、密码保护和登录/解锁消息类型；后者只替换 SID 查询，用固定域身份验证旧录入记录的真实域/SAM 覆盖和查询失败拒绝，以及重序列化缓存。它们不调用真实登录，不能替代域环境锁屏验收。

`CredentialConcurrencyTest` 编译真实 Credential/Provider/PipeClient，使用 STA 事件替身与隔离命名管道，覆盖队列发布与撤销的四种交错各 1,000 次、过期轮次、COM 重入销毁、成功交接、pending read 取消及 100 轮 watcher 句柄回收。barrier 和测试管道覆盖只编入此测试目标，不进入产品 DLL。Debug 构建同时启用 owner-thread 断言：

```powershell
cmake --build build --config Debug --target CredentialConcurrencyTest --parallel 1
ctest --test-dir build -C Debug --output-on-failure -R '^CredentialConcurrencyTest$'
```

注册端支持模块可独立验证，无需打开相机或启动已安装的服务：

```powershell
cmake --build build --config Release --target EnrollmentSupportTest IpcProtocolTest --parallel 1
.\build\tests\enrollment_support\Release\EnrollmentSupportTest.exe
.\build\tests\ipc_protocol\Release\IpcProtocolTest.exe
```

`EnrollmentSupportTest` 使用独立命名管道和自动清理的临时日志目录，覆盖服务请求/ACK、拒绝与断开响应，以及日志编码、截尾和正在写入的日志清空；另以可控时钟验证注册采集断流超时和重复缓存帧不续期，并验证人脸管理更改已落盘但服务未确认时的结果和重载。

`TemplateLearnerTest` 保留真实工作线程，通过可控时钟验证延迟处理、间隔边界和跨日衰减。`CredentialStoreTest` 还以临时数据库和实际时钟验证认证后学习、查询与删除的衔接。

凭据保护回归：`CredentialStoreTest` 验证 V8 加密模板往返、缓存清理、其他身份拒绝、密文/外层 header 篡改拒绝和未升级 V6/V7 拒绝；SYSTEM 专用迁移用例在普通用户进程中明确跳过。`EnrollmentSupportTest` 验证假服务管道在端点身份验证失败时收不到密码或模板字节，并验证管理消息编解码、本人元数据、批量保存、容量失败及 SID 冒用拒绝。

可用 `build/tests/credential_store/Release/CredentialStoreTest.exe --benchmark-unseal` 测量真实 V8 `RestorePlaintext` 加清理：仅创建临时合成数据，5 账户/15 模板、1,000 轮，输出中位数/P95/最大值，结束自动清理；当前身份的基准不能代替 SYSTEM/Session 0 锁屏对照。

`EnrollmentSupportTest` 与服务链接同一 `facelogin_service_requests` 静态库，通过独立管道和临时库验证分发、ACK、空库与损坏库认证失败、学习状态和无效录入请求。测试还使用真实 `PipeServer`，验证 Identification/Impersonation 客户端的启用管理员组授权、普通/deny-only 令牌和匿名客户端拒绝，以及每次检查后恢复服务线程身份。需分别在未提升权限和提升后的管理员进程中运行；仅普通用户用例无法发现管理员也被错误拒绝的回归。

发布 V8 前仍需在 SYSTEM 身份下运行 `CredentialStoreTest.exe`，覆盖 V6/V7 主库/备份迁移及 V8 模板清理、完整性验证、幂等和损坏密文不覆盖原文件；再完成跨账号验证：SYSTEM 运行 `CredentialStoreTest.exe --write-scope-probe <绝对路径>` 生成仅含合成测试数据的密文，将文件复制到普通账号可读目录，该账号运行 `CredentialStoreTest.exe --reject-scope-probe <绝对路径>` 必须成功报告解密被拒绝。完成后删除探针文件。此项及真实 GUI 注册、密码更新、重启后锁屏登录不能由同账号单元测试替代。

## 安装包构建

### 推荐：一键构建

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build_installer.ps1
```

脚本只负责产品构建与打包：显式串行构建 `LockFaceService`、`LockFaceCredentialProvider`、`LockFaceConsole`，恢复前端依赖、生成许可声明、构建 slim 卸载器、按白名单同步资源和已有模型、压缩载荷并生成完整安装包。前端的 TypeScript 编译属于产品构建。完成后输出路径、大小、SHA-256 和 ProductVersion。

### 构建环境排障

- **MSBuild 的 `PATH` / `Path` 重复键或并行失败**：一键脚本在进程内归一化环境变量大小写（合并 PATH 条目），并固定 `--parallel 1`；不修改用户或系统环境。并行失败的底层原因尚未确认，串行是已验证的规避方式。
- **npm 报 `spawn EPERM` 或缓存无法写入**：脚本默认使用 `build/npm-cache`，保留已设置的 `NPM_CONFIG_CACHE`。构建宿主仍须允许 npm/Node 启动子进程及 Go/npm 缓存写入；Codex 内应在调用完整脚本时使用允许构建的执行权限。脚本不能自行绕过宿主沙箱。
- **Windows PowerShell 5.1 继承 PowerShell 7 的模块路径**：脚本在 Desktop 版恢复标准模块搜索目录，避免 `Get-FileHash` 等内置命令无法加载。
- **Wails `-clean` 删除旧产物后受文件锁影响**：一键脚本不再使用 `-clean`，保留构建产物的新鲜度判断；失败立即停止，不自动重复整条构建流程。

### 手动构建与核对

资源目录 `installer/LockFaceSetup/resources/` 被 gitignore，只有 Console 和正式模型会由 CMake 同步，其余文件必须显式准备。手动打包按此顺序：

SFace 自 2026-10-04 起使用清理 initializer graph inputs 的规范化 FP32 文件，运行哈希与原始上游不同；文件名和载荷数量不变。普通构建复用 `assets/models/` 已验证文件；确需补模型时，下载器验证上游、规范化并验证衍生哈希后才替换。不得把原始上游文件直接放入载荷。

1. 显式串行构建产品目标：`cmake --build build --config Release --target LockFaceService LockFaceCredentialProvider LockFaceConsole --parallel 1`。
2. 运行 `npm --prefix installer/LockFaceSetup/frontend ci`，再运行 `scripts/update_third_party_notices.ps1`。
3. 在 `installer/LockFaceSetup/` 构建 slim 卸载器：`wails build -tags slim -platform windows/amd64 -ldflags "-s -w"`；将生成的 EXE 复制到 `resources/uninstall.exe`。
4. 将 Service、Credential Provider 和恰好五个 vcpkg 运行时 DLL 复制到 `resources/`；再从构建工具集的 VC redist（`VC\Redist\MSVC\<版本>\x64\Microsoft.VC*.CRT\`）复制 `msvcp140.dll`、`vcruntime140.dll`、`vcruntime140_1.dll` 三个 app-local CRT DLL（一键脚本自动定位）。Console 与四个模型已由 CMake 放入该目录。
5. 按下方白名单清理并核对 `resources/`，运行 `scripts/make_payload.ps1`。
6. 运行 `wails build -platform windows/amd64 -ldflags "-s -w"`。

开发验证与打包分开：安装器 Go 代码变更后在 `installer/LockFaceSetup/` 单独运行 `go test ./...`，C++ 测试按目标显式构建和运行。

注册页面源文件为 `web/index.html.in`、`web/styles.css` 和 `src/console/CMakeLists.txt` 中 `ENROLLMENT_JS_SOURCES` 列出的 15 个 JS 文件（位于 `web/js/`，`i18n.js` 到 `app_main.js`，列表顺序即拼接与依赖顺序）；CMake 合成为 `build/src/console/index.html`，由生成的 `resource.rc` 嵌入 EXE，不增加运行期资源文件。修改任一源文件后须重建 C++；改动安装器 Go、Vue 或载荷提取逻辑时须重建安装器。单独运行 Wails 不会检测 C++ 资源是否过期。

### 资源白名单

完整安装器与 slim 卸载器使用仓库中的 `installer/LockFaceSetup/build/windows/wails.exe.manifest`，要求管理员运行。Wails 临时绑定生成程序使用 bindings 构建标签，生成绑定无需提权。打包脚本未执行 Authenticode 签名，发布者身份需在发布环节另行验证。

载荷白名单的单一事实源是 [`installer/LockFaceSetup/internal/payload_manifest.txt`](../installer/LockFaceSetup/internal/payload_manifest.txt)：根目录的产品 EXE、五个 vcpkg 运行时 DLL、三个 app-local CRT DLL（`msvcp140/vcruntime140/vcruntime140_1`，满足服务/Console 的 `/MD` 动态 CRT，目标机无需安装 VC++ 运行库）、六份法律文件与 `models/` 下的正式 ONNX 模型各占一行。`scripts/build_installer.ps1` 按它暂存与清理 `resources/`；Go 安装器将其嵌入为静态卸载清单（slim 卸载器同样嵌入该 manifest）；`payload_zip_test.go` 校验 `payload.zip` 内容与它逐项一致，`payload_manifest_test.go` 钉住它与 `requiredModels` 的模型集合一致。

新增载荷文件只需在 manifest 加一行。新增模型还需在 `internal/extract.go` 的 `requiredModels` 补大小与 SHA-256（安装期安全校验需要哈希，故为独立清单，测试保证两表不漂移）。离线工具、旧 DLL、临时文件和其他残留都不得打包。

服务和 Console 依赖的 vcpkg 运行时 DLL 闭包是清单中的五个文件；三个 app-local CRT DLL 覆盖其 `/MD` 动态 CRT 导入（用 `dumpbin /dependents` 核对，导入集就是这三个）。Credential Provider 使用静态 CRT，不需要额外运行时 DLL。DLL 清单或依赖变化时重新检查依赖闭包。

### 许可文件

根目录 `LICENSE`、`THIRD_PARTY_NOTICES.txt`、[`third_party/MODEL_LICENSES.txt`](../third_party/MODEL_LICENSES.txt) 和 [`docs/legal/privacy-notice.txt`](legal/privacy-notice.txt) 是随包许可与隐私说明的事实源。详细模型来源核查记录保留在 [`model-licenses.md`](model-licenses.md)。依赖升级后重新生成第三方声明；`scripts/stage_licenses.ps1` 将许可文件和隐私说明复制到安装载荷和前端。注册 Console 页脚的“许可声明”入口从 Console 同目录读取文书；中文隐私说明与模型许可及其 `.en.txt` 英文版本共六份随包文件，由界面语言选择对应版本。

隐私文书更新时同步安装器 `internal/consent.go` 的版本，并运行暂存脚本及相应构建。安装端确认阅读，Console 另行征得每用户人脸处理授权；两类记录不能互相替代。

### 载荷压缩

完整安装器只嵌入 `payload.zip`；`scripts/make_payload.ps1` 从 `resources/` 生成它。资源有任何改动都要重打包。zip 的正斜线路径、显式目录项和 `resources/` 前缀由 `payload_zip_test.go` 覆盖；不要改成直接嵌入资源目录。slim 卸载器不嵌入载荷。

## 前端开发

注册页面采集流程的无硬件回归：`node tests/enrollment_ui/capture_flow_test.cjs`。该测试覆盖角度间取消、立即重试和旧回调隔离，以及重复预览帧不重绘、不重复传输图像、标注独立更新、布局/DPI 变化重绘和重启后强制同步；预览健康回归覆盖 200ms 源断流/解码/桥接停滞边界、首次启动和原生恢复后首帧的 5 秒等待、静止画面不误报、主动暂停与恢复失败、重连失败重试，以及采集/撤回/切页时的重连隔离。`EnrollmentSupportTest` 另覆盖实际 WIC JPEG 编解码的颜色通道、奇数宽度、横竖图尺寸、输入只读和空帧清除输出；实际 WebView2、摄像头与保存流程仍需 GUI 验收。

```powershell
cd installer/LockFaceSetup/frontend
npm run dev
npm run build
```

`npm run build` 会运行 `vue-tsc --noEmit` 和 Vite 构建。不要手工编辑 `frontend/wailsjs/` 生成绑定。

## 运行与数据目录

生产安装默认将 `DataPath` 设为安装目录。完整认证通过安装后的 Windows 服务与 worker 验证；前台 standalone 入口已移除。服务启动、停止及排障见 [运维手册](operations/operations.md)。worker 只在认证请求后打开相机。

开发时先运行无硬件回归与独立相机诊断工具；完整登录/解锁验收需部署到测试机，由 SCM 启动服务。路径规则见 [代码导航](../DEVELOPMENT.md#sec-paths)。

## 版本号与版本资源

用 `scripts/bump_version.ps1 <x.y.z[-suffix]>` 更新版本号；加 `-Dry` 可预览。脚本同步 CMake、`main.go`、`wails.json` 和 `info.json` 四处版本位置（`info.json` 仅存在于磁盘），并校验替换数量；README 的 release 徽章是 shields.io 动态徽章，不随版本更新。

CMake 产物从根 `project()` 版本生成 VERSIONINFO。Wails 的 `build/windows/info.json` 中语言 ID 应为 `0409`。可用以下命令核对四个 EXE/DLL 的版本资源：

```powershell
(Get-Item <exe>).VersionInfo.ProductVersion
```

界面语言与文案维护见 [localization.md](modules/localization.md)。中英文 JSON 编译进注册页面和安装器；额外的 `PRIVACY.en.txt`、`MODEL_LICENSES.en.txt` 由许可暂存脚本从规范源复制，同时列入载荷白名单和完整/slim 安装器的前端资源。安装器前端构建会先执行 `node tests/i18n/check.cjs`（从仓库根目录运行时的路径）。
