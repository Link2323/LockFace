# 人脸认证服务

[父服务](../../src/service/FaceService.cpp)以 SYSTEM 身份管理配置、凭据库和身份匹配，对外提供[公共管道](../contracts/ipc.md)。一次性 worker 持有相机和推理模型，通过[私有管道](../contracts/auth-worker-ipc.md)返回结果。密码解密和凭据交付留在父进程。

## 职责与生命周期

1. **启动**。校验目录、主库与备份，只接受 [V8/SFC1](../contracts/users-dat.md)。校验失败保留原件并拒绝启动，清理残留临时文件失败也阻止启动。父进程常驻密文快照和计数。
2. **锁屏**。异步预载 worker、模型和设备无关的图骨架。可枚举设备，不得绑定设备、连接相机引脚或解密模板。
3. **认证**。`Acquire` 按原截止时间等待就绪。使用凭证阻止解锁事件提前回收 worker。父服务每轮只恢复一次模板，所有退出路径清零。模型、通信或推理出错时拒绝人脸认证，保留 Windows 密码登录。
4. **回收**。成功时先交付凭据并等 ACK，再回收 worker。失败时按锁屏状态补建。解锁或登录时释放闲置 worker。进程隔离用来回收 DirectShow 驱动句柄和推理运行时内存，不能只看单轮耗时决定复用。

`AuthenticationResidency` 串行管理加载与释放，创建和回收进程时不持状态锁。会话事件只提交请求。重载按配置版本确认，旧的 Ready/Failed 不能完成新请求。未锁屏时重载不唤醒已卸载的模型。退出前先停驻留线程，再释放宿主依赖。

<a id="data-path"></a>
### 数据路径

安装器默认将 `DataPath` 设为安装目录。服务按 EXE 目录的所有者和 DACL 判定生产模式。生产服务只接受 EXE 所在目录。开发目录中的服务读取 `DataPath`，空值回退到 `%ProgramData%\LockFace`，结果须在开发白名单内。

Credential Provider 和注册程序直接读取 `DataPath`，空值也回退到 `%ProgramData%\LockFace`。修改路径时联查三个组件和安装器。

不可信目录或权限收紧失败会阻止启动。先校验所有者，再修复 DACL。客户端差异见[路径校验](windows-clients.md#datapath-差异)。

## 认证流水线

[AuthPipeline](../../src/service/auth_pipeline.cpp) 从锁屏请求开始共用 **5 秒**，包括模型等待、相机启动、曝光和推理。各阶段都要响应取消和断开，任何局部计时都不能延长总时限。

- 首帧到达后，`GrabCameraFrame` 只用递增的源序号刷新计时。连续 200 ms 无新帧时先提示断流再回收异步任务。首帧等待和驱动阻塞仍受总时限约束。序号不能识别驱动以新序号反复提交的静止图像。
- 预热阶段只复用同轮、新鲜且满足稳定条件的检测结果。首个计帧前才允许调整控件。写入后等驱动响应并重新取帧，旧帧不能计入证据。
- 每个计入帧都须通过双模型活体检测（PAD），相邻计帧至少间隔 60 ms。严格档 5 帧绑定第 1、3、5 帧，标准档 3 帧和极速档 2 帧逐帧绑定。绑定必须指向同一 SID，不能用部分结果放行。
- 身份返回 `Retry` 时不计帧。连续重试 2 秒失败，仅接受身份后重置。无脸和持续 PAD 拒绝分别在 2.5 秒、2 秒快速失败。明确拒绝不能通过重新调曝光或重新计帧改写。

### 曝光与标定

`exposure_control` 默认开启。标定只在注册端执行，锁屏只使用已验证的能力。预览和认证按设备路径、驱动、实际采集宽高、子类型、帧间隔和算法版本计算键。`data/camera-<SHA256>.profile` 存能力和偏差，`.state` 存日常曝光进度。键不明时禁用持久化；旧版、损坏或不匹配的记录不重放。详见[注册标定](windows-clients.md#预览与标定)。

启动时不重放缓存。检出人脸且亮度低于 180 时先识别，即使低于 25 也一样。首帧特征提取失败或身份可重试，且下一帧亮度仍在 50～120 之外时才补救。人脸亮度达到 180，或极暗、过曝且无脸时可直接补救。

首次补救才重放缓存或恢复自动曝光。自动曝光能在 1.5 秒内稳定到 50～120 时优先使用。人脸调节最多两次，无脸恢复最多一次。USB 重连后即使手动参数读回正常，仍需看新帧的实际亮度。

能力格式和算法版本为 3，旧版键不会被重放。注册预览和 worker 使用相同的候选排序。进入调节流程且人脸亮度低于 50 时，只考虑当前曝光模式下验证过的背光补偿、亮度和自动曝光下可独立调节的增益。写入前核对范围、步长和原值。按预计落点与 75 的差距、响应时间、稳定时间及各项连续偏差排序。全帧平均亮度比人脸高至少 35 时提高背光补偿优先级。单项预计不足时才能选择同一模式实测过的背光补偿与亮度组合，预计超过 120 则排除。每轮最多尝试两项，撤销后须确认回到原亮度附近才能切换。认证时新帧确认无效、过亮或不能确认稳定时回退。注册预览另有[连续达标时临时保留提亮的规则](windows-clients.md)。正常结束前恢复借用的控件。已由其他应用修改的值不强制写回。强制终止进程时可能来不及恢复。厂商扩展只供离线工具读取。

增益无效时跳过增益写入。运动验证不足时保持保守曝光上限。连续三次稳定测量与预期不符，只停用当前模式对应项，提示预览复核。没有响应证据时至少等 900 ms，漂移时不确认。未确认的写入在首个计帧前最多接续复核一次，复核不改硬件。参数保存依据是测量与稳定性，认证成功或失败均不能替代这些证据。切换光照后须重新评估缓存。

## 摄像头与模型

worker 使用 MTA，注册预览使用 UI STA。DirectShow 复用当前公寓，初始化与释放在同一线程完成。指定 `DevicePath` 后不得换设备。USB 重连后若找不到目标，认证预算前半段每 200 ms 重新枚举，预载不等待。

YUY2 和 MJPG 优先分别直连 AVI、MJPEG 解码器。直连失败时先断开两端并移除可选滤镜，再用 Intelligent Connect。清理失败则中止。实机 16 轮 MJPEG 直连通过只能说明该设备可用，无法确定间歇掉线的原因。

| 模型 | 输入/输出 | 用途 |
|---|---|---|
| `det_10g_gnkps.onnx` | 512×512，框与 5 个关键点 | SCRFD 检测、相似变换对齐 |
| `face_recognition_sface_2021dec.onnx` | 112×112，128 维 embedding | SFace 身份识别 |
| `MiniFASNetV2.onnx`、`MiniFASNetV1SE.onnx` | 2.7× / 4.0× 人脸裁剪 | 双模型融合 PAD |

创建推理会话前校验四个模型的 SHA-256。变更时联查 `src/common/model_hashes.h`、[安装器清单](../BUILD.md#资源白名单)和[模型来源](../model-licenses.md)。ORT 警告与错误写入宿主日志，避免 Session 0 控制台输出拖慢加载。回调不得向 C 接口抛出异常。

## 当前关键值

- **身份匹配**。SFace 距离默认上限 1.00，可调范围 0.70～1.00，最佳与次佳距离比上限 0.75。尚无生产误受率结论。替换模型需分别复核同人跨角度和异人分布、旧库兼容性，不能沿用旧模型阈值。
- **活体检测**。双 MiniFAS 各占一半，默认阈值 0.28（标定点 0.281）。原标定对应严格 5 帧。标准 3 帧为默认，极速 2 帧为实验档，两者沿用逐帧阈值，未单独标定。相邻帧相关，不能直接用单帧误受率的幂推算整轮风险。
- **证据范围**。2026-12-12 单台 4K USB Camera 各取一段真人和手机静态照片样本。按至少 60 ms 间隔各取 180 帧，按 2、3、5 帧分别分成 90、60、36 个窗口，真人全过，照片全拒。三档复用同一组样本，未测身份绑定或真实锁屏攻击。更换 PAD 模型要沿用各自预处理，用独立样本标定和验证。

## 隐私删除与学习隔离

`CredentialRepository` 在管道线程持锁完成认证，退出作用域时先清零再解锁。写入前在锁外停止学习器，再持锁修改数据库和清理恢复文件。不得让旧快照覆盖删除。SFace 当前禁用学习，不启动学习线程。

`WITHDRAW_CONSENT` 绑定实际客户端 SID，先持久接受待办并禁用该账户认证，再执行删除。失败跨重启保留并自动重试。普通删除与撤回的确认条件见[公共管道](../contracts/ipc.md)和[存储契约](../contracts/users-dat.md)。

## 验证与计时

先运行[无硬件回归](../BUILD.md#验证)，再按改动验证 Session 0、锁屏插拔和 worker 异常退出。完整耗时从凭据端发请求计到 Windows `ReportResult`。预载只计请求后的剩余等待，相机初始化与首回调、预热与检测可能重叠。历史样机主要等待相机启动和首帧，不能把各分项相加或将其当作其他设备的性能保证。

<a id='camera-probes'></a>
## 相机桌面探针

在仓库根目录运行以下命令。

摄像头标定可用独立桌面探针验证。以下命令只打开唯一同名的设备，运行前关闭其他占用相机的程序。替换名称即可测试其他设备。第二条检查实际采集模式与缓存键可用性，第三条按注册流程测两个模式，输出统计并恢复参数，不写正式缓存。静止阶段正对摄像头，运动阶段缓慢左右转头。仅检查静态响应时可保持不动。第四条带 `--preview` 的命令要求相机支持手动背光补偿和可读写的曝光、增益。它在 1280×720 下测量背光补偿往返，在内存中生成该项能力，再运行注册预览调节器。独立复测至少 8 帧且至少 80% 的人脸亮度落在 50～120，恢复控件成功后才返回成功。

```powershell
cmake --build build --config Release --target ExposureResponseProbe CameraCalibrationProbe
.\build\tools\camera_lifecycle\Release\ExposureResponseProbe.exe --modes "4K USB Camera"
.\build\tools\camera_lifecycle\Release\CameraCalibrationProbe.exe "4K USB Camera" assets\models\det_10g_gnkps.onnx
.\build\tools\camera_lifecycle\Release\CameraCalibrationProbe.exe "4K USB Camera" assets\models\det_10g_gnkps.onnx --preview
```

对 4K USB Camera（2BDF:02B1）复测标准图像控制时，先关闭其他相机应用。以下工具只匹配该型号且要求唯一设备。每条命令都会实际打开相机，正常退出时恢复并回读原参数。将 640 改为 1280 可测录入模式。第一条实测命令比较自动与手动模式、曝光、增益、背光补偿和亮度，读取厂商扩展数据并只输出长度或变动标志。第二条实测命令检查组合和回退。最后一条需要持续左右转头。输出中的 face 为末尾 600 ms 人脸亮度中位数，-1 表示没有有效人脸。运动行单独统计 3 秒内的帧差和关键点运动。

```powershell
cmake --build build --config Release --target CameraControlProbe
.\build\tools\camera_lifecycle\Release\CameraControlProbe.exe 640 assets\models\det_10g_gnkps.onnx
.\build\tools\camera_lifecycle\Release\CameraControlProbe.exe 640 assets\models\det_10g_gnkps.onnx --combined
.\build\tools\camera_lifecycle\Release\CameraControlProbe.exe 640 assets\models\det_10g_gnkps.onnx --motion
```
