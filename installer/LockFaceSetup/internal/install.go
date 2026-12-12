package internal

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sync"
)

type progress func(percent int, step, status, detail string)

var installLock sync.Mutex

type installStep struct {
	percent           int
	name              string
	apply             func() error
	undo              func() error
	stopOnUndoFailure bool
}

// A step can fail after partial mutation. Include its own compensation.
// Never restart an old service against a partially restored installation.
func runInstall(steps []installStep, emit progress, resume func() error, recoveryDir string) (keepRecovery bool, err error) {
	for i, step := range steps {
		emit(step.percent, step.name, "running", "")
		if cause := step.apply(); cause != nil {
			emit(step.percent, step.name, "fail", cause.Error())
			emit(step.percent, UIText("恢复安装前状态"), "running", "")
			var failed []error
			for j := i; j >= 0; j-- {
				if undo := steps[j].undo; undo != nil {
					if e := undo(); e != nil {
						failed = append(failed, fmt.Errorf("%s: %w", steps[j].name, e))
						// If the new service could still be running, do not
						// swap its binaries, registration or configuration.
						if steps[j].stopOnUndoFailure {
							break
						}
					}
				}
			}
			if len(failed) == 0 {
				if e := resume(); e != nil {
					failed = append(failed, e)
				}
			}
			if len(failed) > 0 {
				err = fmt.Errorf(UIText("%s失败：%v。恢复不完整：%v。请保留 %s 并重试安装。"), step.name, cause, errors.Join(failed...), recoveryDir)
				emit(step.percent, UIText("恢复安装前状态"), "fail", err.Error())
				return true, err
			}
			emit(step.percent, UIText("恢复安装前状态"), "done", "")
			return false, fmt.Errorf(UIText("%s失败：%v。已撤销本次部署。"), step.name, cause)
		}
		emit(step.percent, step.name, "done", "")
	}
	return false, nil
}

// SetDirectoryACL recursively applies program permissions. Always reapply
// the stricter data ACL, including after a partial failure of the first pass.
func protectInstall(root string) error {
	data := filepath.Join(root, "data")
	if err := os.MkdirAll(data, 0755); err != nil {
		return err
	}
	rootErr := SetDirectoryACL(root)
	dataErr := SetDataDirectoryACL(data)
	return errors.Join(rootErr, dataErr)
}

func Install(root, version string, emit progress) error {
	installLock.Lock()
	defer installLock.Unlock()
	root = filepath.Clean(root)
	if !filepath.IsAbs(root) || filepath.Dir(root) == root {
		return errors.New(UIText("请选择有效的安装目录。"))
	}
	emit(0, UIText("校验安装资源"), "running", "")
	if err := ValidateEmbeddedResources(); err != nil {
		return fmt.Errorf(UIText("安装资源校验失败: %v"), err)
	}
	values, err := saveValues(setupValues())
	if err != nil {
		return fmt.Errorf(UIText("无法读取安装前状态：%v"), err)
	}
	provider, err := saveValues(providerValues())
	if err != nil {
		return fmt.Errorf(UIText("无法读取安装前状态：%v"), err)
	}
	prior, err := inspectService()
	if err != nil {
		return fmt.Errorf(UIText("无法读取安装前状态：%v"), err)
	}
	defer prior.close()
	emit(5, UIText("设置数据目录权限"), "running", "")
	if err = protectInstall(root); err != nil {
		return fmt.Errorf(UIText("设置安装目录安全权限失败: %v"), err)
	}
	files, err := newDeployment(root)
	if err != nil {
		return fmt.Errorf(UIText("复制文件失败: %v"), err)
	}
	keep := false
	defer func() {
		if !keep {
			if e := files.cleanup(); e != nil {
				emit(100, UIText("清理临时文件"), "warn", e.Error())
			}
		}
	}()
	emit(10, UIText("复制文件"), "running", "")
	if err = ExtractAll(files.stage(), func(i, total int, name string) { emit(10+i*25/total, UIText("复制文件"), "running", name) }); err != nil {
		return fmt.Errorf(UIText("复制文件失败: %v"), err)
	}
	if err = files.validate(); err != nil {
		return fmt.Errorf(UIText("安装资源校验失败: %v"), err)
	}
	if err = ValidateInstalledModels(files.stage()); err != nil {
		return fmt.Errorf(UIText("模型文件校验失败: %v"), err)
	}

	changed := false
	config := filepath.Join(root, "data", "config.json")
	configCreated := false
	steps := []installStep{
		{percent: 40, name: UIText("停止已有服务"), apply: func() error { return stopForUpdate(prior.service) }},
		{percent: 45, name: UIText("关闭运行中的程序"), apply: func() error {
			for _, image := range []string{"LockFaceService.exe", "LockFaceConsole.exe"} {
				if _, e := KillProcessesByName(image); e != nil {
					emit(45, UIText("关闭运行中的程序"), "warn", e.Error())
				}
			}
			return nil
		}},
		{percent: 50, name: UIText("复制文件"), apply: files.publish, undo: files.restore},
		{percent: 55, name: UIText("校验已复制模型"), apply: func() error { return ValidateInstalledModels(root) }},
		{percent: 60, name: UIText("配置注册表路径"), apply: func() error {
			if e := WriteRegString("InstallPath", root); e != nil {
				return e
			}
			if e := WriteRegString("DataPath", root); e != nil {
				return e
			}
			if e := SetRegistryKeyACL(); e != nil {
				return e
			}
			return RecordConsent()
		}, undo: func() error { return restoreValues(values) }},
		{percent: 63, name: UIText("写入默认设置"), apply: func() error {
			if e := os.MkdirAll(filepath.Join(root, "log"), 0755); e != nil {
				return e
			}
			_, e := os.Stat(config)
			configCreated = os.IsNotExist(e)
			return EnsureConfigDefaults(config)
		}, undo: func() error {
			if !configCreated {
				return nil
			}
			if e := os.Remove(config); e != nil && !os.IsNotExist(e) {
				return e
			}
			return nil
		}},
		{percent: 67, name: UIText("验证目录权限"), apply: func() error { return protectInstall(root) }},
		{percent: 72, name: UIText("注册登录组件"), apply: func() error { return RegisterCOMDLL(filepath.Join(root, "LockFaceCredentialProvider.dll")) }, undo: func() error { return restoreValues(provider) }},
		{percent: 80, name: UIText("安装并启动认证服务"), apply: func() error {
			changed = true
			return prior.install(filepath.Join(root, "LockFaceService.exe"))
		}, undo: prior.undoStart, stopOnUndoFailure: true},
	}
	keep, err = runInstall(steps, emit, func() error { return prior.restore(changed) }, files.work)
	if err != nil {
		return err
	}
	if err = WriteUninstallEntry(root, version); err != nil {
		emit(95, UIText("完成"), "warn", UIText("写入应用列表条目失败：")+err.Error())
	}
	emit(100, UIText("完成"), "done", "")
	return nil
}
