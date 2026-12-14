# LockFace 开发约定

按需查阅[模块文档](docs/modules/)、[契约](docs/contracts/)和[构建指南](docs/BUILD.md)。文档与实现冲突时核对代码和实际构建、验证结果，修正本次涉及的事实，简报其他不一致。

## 通用约束

- 仅支持 Windows x64。核心使用 C++20 和 `/utf-8`，不要依赖本机默认代码页。
- 从问题本身出发，查明原因后做最小完整修复。有更直接的做法就指出。可逆细节自行判断，仅在歧义影响目标、验收或不可逆操作时提问。汇报结论和影响决策的信息。
- Git 提交使用 `type(scope): 描述`。
- 机器可见标识统一使用 LockFace；卸载器和开发注销脚本只清理 LockFace，不处理旧 FaceLogin 注册表项和目录。源码内部前缀（命名空间 `facelogin::`、日志宏 `FACELOGIN_*`、CMake 函数与静态库目标 `facelogin_*`）保留历史命名。
- 按现有同步方式保护共享状态：Win32 临界区、原子变量和事件。各模块的线程归属和锁约束见对应模块文档。
- 函数以 `bool` 返回成功状态，详细错误通过 `FACELOGIN_ERROR` 记录；不用异常做控制流。
- Go 代码使用 `gofmt`。密码不得写入日志，所有退出路径都要清零敏感缓冲区。

## 构建与打包

- 按[构建指南](docs/BUILD.md)操作。打包优先用 `scripts/packaging/build_installer.ps1`，版本同步用 `scripts/packaging/bump_version.ps1`。
- 修改源文件，通过构建工具重新生成产物。
- 默认复用[现有模型](assets/models/README.md)，仅在新克隆缺模型、哈希校验失败或明确要求升级时下载。依赖或模型变更须同步来源、许可和随包声明。
- 清理本次验证和下载的临时文件，保留正式 `build/` 输出。

## 验证与文档同步

- 修改用户可见文案时同步补齐简体中文和英文；语言规则、文案入口与检查见 [`docs/modules/localization.md`](docs/modules/localization.md)。
- 代码改动至少运行对应模块的构建或静态检查。安装器改动运行 `go test ./...`；前端改动运行 `npm run build`，命令目录和其他验证入口见 [`docs/BUILD.md`](docs/BUILD.md)。
- 认证、相机和 Credential Provider 路径若未由自动化覆盖，交付时说明是否执行 GUI 或锁屏实测；未执行时说明原因。
- 若改动影响路径、协议、模型、部署资源、CLSID、配置或 `users.dat` 格式，同步更新相关契约/模块文档；仅在稳定约束或导航入口变化时更新 `AGENTS.md`。
