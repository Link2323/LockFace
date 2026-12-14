# LockFace 运维手册

Windows 10 21H2+ 或 Windows 11 x64，需支持 1280×720 的摄像头及 WebView2 Runtime。安装和管理服务需要管理员权限。VC++ 运行库随包部署。

**升级兼容性**　当前服务仅支持 V8/SFC1。旧版主库或备份会阻止服务启动，覆盖安装时会触发安装器回滚流程。若日志显示不支持的数据库版本，请保留原文件，使用 Windows 密码登录。卸载会删除 LockFace 用户数据，不能用作保留录入的升级方式。

## 先查日志

查看 `HKLM\SOFTWARE\LockFace` 的 `DataPath`，默认日志在 `%ProgramFiles%\LockFace\log\`。按同一时间段对照以下 UTF-8 日志。非默认目录见[路径规则](../modules/face-service.md#data-path)。

| 日志文件 | 来源 |
|---|---|
| `service.log` | 人脸识别服务 |
| `auth_worker.log` | 一次性认证子进程（模型、相机、资源回收） |
| `credential_provider.log` | 登录界面组件 |
| `console.log` | 注册控制台 |

## 常见问题

| 现象 | 检查步骤 |
|---|---|
| 服务启动失败或报 1053 | 检查同目录的 DLL、数据库版本与目录权限。若未生成服务日志，查 Windows 事件、代码完整性与安全软件记录，核实安装包来源和拦截原因。 |
| 崩溃后没有恢复 | 用 `sc.exe qfailure LockFaceService` 核对 SCM 恢复设置，检查已安装版本和服务事件。 |
| 锁屏无磁贴或一直加载 | 确认已录入、组件已注册且未禁用。对照服务预载日志与 worker 的模型加载或 SHA-256 错误，校验失败时恢复匹配版本的模型。 |
| 锁屏立即亮灯 | 预载阶段不打开相机。核对认证请求时间、已部署版本及其他应用占用。 |
| 无画面或冻结 | 记录时间，检查设备管理器、所选设备、驱动和占用。依次核对源回调、预览缓存和页面解码，区分断流与界面停刷。指定设备缺席时不会换机。 |
| 识别失败 | 对照 `face luma`、`closest identity distance` 和活体结果。检查光线、遮挡和距离。重连后即使参数读回正常，也要观察实际画面。 |
| 人脸通过但 Windows 拒绝 | 检查密码是否已变更，按[账户类型](../modules/windows-clients.md#账号身份)核对 UPN 或域和用户名。 |
| 密码输入被打断 | 核对已部署的 Credential Provider 版本，复查失败后是否重枚举，以及切换磁贴时是否取消认证。 |

## worker 与相机诊断

1. `service.log` 出现 `Authentication worker ready in ... ms`；此时默认配置尚未打开摄像头。
2. 收到认证请求后，`auth_worker.log` 才出现相机初始化和认证处理记录。
3. 成功时，`service.log` 出现 `Credentials sent ...`，随后是 `Authentication worker timing ...`。
4. 解锁后任务管理器中只有父 `LockFaceService.exe`，不存在命令行带 `-auth-worker` 的进程。

若内存或句柄持续增长，对比多轮 worker 就绪时的父服务资源和回收日志。开发机可运行以下测试隔离驱动问题，再在 Session 0 实测。

```powershell
.\build\tools\camera_lifecycle\Release\CameraLifecycleTest.exe --mode child --cycles 100 --settle-ms 500
```

每轮必须拿到 10 个 640×480 有效帧；child 模式父进程的句柄、线程和 private bytes 应无随轮次线性增长。
