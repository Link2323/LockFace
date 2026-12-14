# LockFace 构建与打包

适用于 Windows x64。除非另有说明，在仓库根目录用 PowerShell 执行。已配置 `build/` 时可直接[打包](#安装包构建)。

| 脚本目录 | 用途 |
| --- | --- |
| [models](../scripts/models/) | 下载和校验模型、规范化 ONNX 导出、分析 PAD 校准结果 |
| [packaging](../scripts/packaging/) | 同步版本号、生成载荷、构建安装包 |
| [licenses](../scripts/licenses/) | 生成第三方声明、同步随包许可和隐私文档 |
| [dev](../scripts/dev/) | 恢复 WebView2 依赖、注销开发环境中的服务和凭据提供程序 |

## 首次配置

安装 Visual Studio C++ 工具、CMake 和 vcpkg。打包还需 Go、Node.js 和 Wails CLI（`go install github.com/wailsapp/wails/v2/cmd/wails@latest`）。

- 缺少 `third_party/webview2/lib/WebView2LoaderStatic.lib` 时运行 `powershell -ExecutionPolicy Bypass -File scripts/dev/restore_webview2.ps1`。
- 复用 `assets/models/` 中的模型。缺失或校验失败时按[模型说明](../assets/models/README.md)恢复。

按本机 Visual Studio 版本和 vcpkg 位置调整以下命令。首次配置会按 `vcpkg.json` 安装依赖。

```powershell
cmake -B build -S . -G 'Visual Studio 18 2026' -DCMAKE_TOOLCHAIN_FILE='C:/vcpkg/scripts/buildsystems/vcpkg.cmake'
```

## 安装包构建

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/packaging/build_installer.ps1
```

[打包脚本](../scripts/packaging/build_installer.ps1)自动构建三个 C++ 组件、恢复前端依赖、生成声明并打包。输出为 `installer/LockFaceSetup/build/bin/LockFaceSetup.exe`。脚本报告版本和 SHA-256，不执行自动化回归或 Authenticode 签名。

手动排查时按脚本顺序核对。先构建产品和 slim 卸载器，将卸载器放到 `resources/uninstall.exe`，再按白名单同步资源，用 [make_payload.ps1](../scripts/packaging/make_payload.ps1) 生成 `payload.zip`，最后构建完整安装器。只有完整安装器嵌入载荷。

### 资源白名单

- [payload_manifest.txt](../installer/LockFaceSetup/internal/payload_manifest.txt) 定义打包与卸载清单。脚本会清理 `resources/` 中的清单外文件，资源变更后须重新打包。
- 变更模型时同步 [extract.go](../installer/LockFaceSetup/internal/extract.go) 中 `requiredModels` 的大小与 SHA-256。运行时依赖变化时用 `dumpbin /dependents` 核对 DLL 和 CRT。
- 依赖变化后运行 `scripts/licenses/update_third_party_notices.ps1`。修改[模型许可](../third_party/MODEL_LICENSES.txt)或[隐私说明](legal/privacy-notice.txt)时同步英文版，隐私说明还需更新 `internal/consent.go` 的版本。用 `scripts/licenses/stage_licenses.ps1` 同步载荷和前端副本。

## C++ 构建

```powershell
cmake --build build --config Release --parallel
```

服务和 Credential Provider 分别输出到 `build/src/service/Release/` 和 `build/src/provider/Release/`。Console 输出到 `installer/LockFaceSetup/resources/`。单独构建组件或诊断工具时追加 `--target <目标名>`。

## 前端开发

- **注册页面**改 `web/` 源文件。新增 JS 按依赖顺序加入 [ENROLLMENT_JS_SOURCES](../src/console/CMakeLists.txt)，再重建 `LockFaceConsole`。单独运行 Wails 不会更新嵌入页面。
- **安装器界面**在 `installer/LockFaceSetup/frontend/` 运行 `npm ci`，用 `npm run dev` 开发，`npm run build` 验证。不要手改 `wailsjs/` 生成绑定。
- **中英文文案**按[本地化指南](modules/localization.md)同步更新。

## 验证

按改动范围选择命令。第一条会构建并运行无硬件 C++ 回归。

```powershell
cmake --build build --config Release --target check --parallel 1
node tests/enrollment_ui/capture_flow_test.cjs
node tests/i18n/check.cjs
```

只重跑已构建的测试用 `ctest --test-dir build -C Release --output-on-failure -L automated`。安装器测试在 `installer/LockFaceSetup/` 运行 `go test ./...`。

### 需要额外环境的验证

- 权限相关改动要分别在普通和提升权限的终端运行 `AclUtilTest`、`EnrollmentSupportTest`。
- 发布 V8 前用 SYSTEM 运行 `CredentialStoreTest.exe`，再用 `--write-scope-probe <绝对路径>` 生成合成数据。复制到普通账户可读目录，由该账户用 `--reject-scope-probe <绝对路径>` 确认解密被拒绝，随后删除探针文件。
- 相机与曝光调节见[桌面探针](modules/face-service.md#camera-probes)。完整验收需在测试机安装，由 SCM 启动服务，实测 GUI 注册、密码更新、重启后登录与解锁。服务管理见[运维手册](operations/operations.md)。

## 构建环境排障

| 现象 | 处理 |
|---|---|
| CMake 生成器不匹配 | 核对 `build/CMakeCache.txt` 与本机 Visual Studio 版本 |
| MSBuild 报重复 PATH 或并行失败 | 用打包脚本归一化环境，单独构建时改用 `--parallel 1` |
| npm 报 `spawn EPERM` 或写缓存失败 | 检查子进程权限和 `NPM_CONFIG_CACHE`，脚本默认使用 `build/npm-cache` |
| Wails 无法覆盖旧产物 | 关闭占用输出文件的进程后重新打包 |

## 版本号与版本资源

用 `scripts/packaging/bump_version.ps1 <x.y.z[-suffix]> -Dry` 预览，去掉 `-Dry` 写入。重建后用 `(Get-Item <文件路径>).VersionInfo.ProductVersion` 核对 EXE 和 DLL。
