package main

import (
	"context"
	"fmt"
	"os"
	"path/filepath"
	"strings"

	"LockFaceSetup/internal"

	"github.com/wailsapp/wails/v2/pkg/runtime"
)

// App struct
type App struct {
	ctx           context.Context
	uninstallMode bool
}

// NewApp creates a new App application
func NewApp() *App {
	return &App{uninstallMode: startupUninstall || uninstallerBuild}
}

// startup is called when the app starts. The context is saved so we can call runtime methods.
func (a *App) startup(ctx context.Context) {
	a.ctx = ctx
}

// GetMode tells the frontend where to land: "uninstall" opens on the
// uninstall page (slim uninstaller build, or full installer launched with
// --uninstall). "locked" means the build has no install capability at all
// (slim) and the mode tabs are hidden.
func (a *App) GetMode() map[string]bool {
	return map[string]bool{
		"uninstall": a.uninstallMode,
		"locked":    uninstallerBuild,
	}
}

func (a *App) GetLanguageSettings() map[string]string {
	return map[string]string{"locale": internal.UILanguage(), "mode": internal.LanguageMode()}
}

func (a *App) SetLanguageMode(mode string) bool {
	if !internal.SetUILanguageMode(mode) {
		return false
	}
	if a.ctx != nil {
		title := internal.UIText("LockFace 安装程序")
		if a.uninstallMode {
			title = internal.UIText("LockFace 卸载程序")
		}
		runtime.WindowSetTitle(a.ctx, title)
	}
	return true
}

// ProgressEvent is sent to the frontend during install/uninstall.
type ProgressEvent struct {
	Percent int    `json:"percent"`
	Step    string `json:"step"`
	Status  string `json:"status"` // "running", "done", "warn", "fail"
	Detail  string `json:"detail,omitempty"`
}

func (a *App) emit(percent int, step, status, detail string) {
	runtime.EventsEmit(a.ctx, "setup:progress", ProgressEvent{
		Percent: percent,
		Step:    step,
		Status:  status,
		Detail:  detail,
	})
}

// GetDefaultPaths returns default install and data paths for the frontend.
func (a *App) GetDefaultPaths() map[string]string {
	return map[string]string{
		"installDir": internal.ReadRegString(REGVAL_INSTALL_PATH, internal.GetDefaultInstallDir()),
	}
}

// PickDirectory opens a native folder picker dialog and returns the selected path.
// Returns empty string if the user cancels.
func (a *App) PickDirectory() string {
	dir, err := runtime.OpenDirectoryDialog(a.ctx, runtime.OpenDialogOptions{
		Title: internal.UIText("选择安装目录"),
	})
	if err != nil {
		return ""
	}
	if dir != "" && !strings.Contains(strings.ToLower(filepath.Base(dir)), "lockface") {
		dir = filepath.Join(dir, "LockFace")
	}
	return dir
}

// IsInstalled checks whether LockFace is already installed by verifying
// the registry InstallPath exists and the install directory itself exists.
func (a *App) IsInstalled() bool {
	installDir := internal.ReadRegString(REGVAL_INSTALL_PATH, "")
	if installDir == "" {
		return false
	}
	return internal.DirExists(installDir)
}

// Install forwards Wails progress and the final result.
func (a *App) Install(installDir string) map[string]interface{} {
	if err := internal.Install(installDir, appVersion, a.emit); err != nil {
		return result(false, err.Error())
	}
	return result(true, internal.UIText("安装完成。"))
}

// LaunchConsole starts the enrollment console detached: elevated token
// inherited (no second UAC prompt) and the WEBVIEW2_* env vars that Wails's
// go-webview2 blanks in this process are stripped by StartProgram. Called
// from the frontend finish page when its "open enrollment wizard" checkbox
// stays checked. A startup failure is returned, not fatal — the user can
// still run LockFaceConsole.exe manually from the install directory.
func (a *App) LaunchConsole() map[string]interface{} {
	installDir := internal.ReadRegString(REGVAL_INSTALL_PATH, "")
	if installDir == "" {
		installDir = internal.GetDefaultInstallDir()
	}
	consolePath := filepath.Join(installDir, "LockFaceConsole.exe")
	if !internal.FileExists(consolePath) {
		return result(false, internal.UIText("未找到注册程序：")+consolePath)
	}
	if err := internal.StartProgram(consolePath); err != nil {
		return result(false, internal.UIText("打开注册向导失败：")+err.Error())
	}
	return result(true, "")
}

// Uninstall runs the full uninstallation.
func (a *App) Uninstall() map[string]interface{} {
	var err error
	cleanupFailed := false
	rebootRequired := false

	a.emit(0, internal.UIText("开始卸载"), "running", "")

	// Step 1: Stop and delete service
	a.emit(0, internal.UIText("停止并删除认证服务"), "running", "")
	if err = internal.StopAndDeleteService(); err != nil {
		a.emit(0, internal.UIText("停止并删除认证服务"), "fail", err.Error())
		return result(false, err.Error())
	}
	a.emit(30, internal.UIText("停止并删除认证服务"), "done", "")

	installDir := internal.ReadRegString(REGVAL_INSTALL_PATH, "")
	if installDir == "" {
		// A previous uninstall may have removed the registry key while a
		// locked file was deferred until reboot. Recover the default install
		// directory so a second uninstall can finish the cleanup.
		defaultDir := internal.GetDefaultInstallDir()
		if internal.IsSafeInstallDir(defaultDir) {
			installDir = defaultDir
		}
	}
	// Step 1.5: Close programs whose files are about to be deleted, so
	// removal finishes now instead of deferring to the reboot queue. Best
	// effort only — the reboot-pending path below already covers survivors.
	a.emit(30, internal.UIText("关闭运行中的程序"), "running", "")
	for _, image := range []string{"LockFaceService.exe", "LockFaceConsole.exe"} {
		internal.StopInstalledProcesses(installDir, image)
	}
	a.emit(30, internal.UIText("关闭运行中的程序"), "done", "")

	// Step 2: Unregister COM DLL
	a.emit(30, internal.UIText("注销登录组件"), "running", "")
	if installDir != "" {
		dllPath := filepath.Join(installDir, "LockFaceCredentialProvider.dll")
		if err = internal.UnregisterCOMDLL(dllPath); err != nil {
			cleanupFailed = true
			a.emit(30, internal.UIText("注销登录组件"), "warn", err.Error())
		} else {
			a.emit(50, internal.UIText("注销登录组件"), "done", "")
		}
	} else {
		internal.UnregisterCOMDLL("")
		a.emit(50, internal.UIText("注销登录组件"), "done", "")
	}

	// Step 3: Delete installed program files AND user data (data/, log/,
	// camera_tune.state) and
	// remove the install directory if it becomes empty. This is a FULL purge —
	// enrolled faces, config, and logs are gone (the frontend warns about this
	// before uninstall). The directory itself is only removed after every file
	// we own has been deleted and the folder is confirmed empty, so an
	// unexpected/unknown file (not deployed by us) leaves the dir in place and
	// never gets silently wiped.
	a.emit(50, internal.UIText("删除程序文件"), "running", "")
	if installDir != "" && internal.DirExists(installDir) {
		if !internal.IsSafeInstallDir(installDir) {
			cleanupFailed = true
			a.emit(50, internal.UIText("删除程序文件"), "warn", internal.UIText("安装目录校验失败，已保留该目录。"))
		} else {
			removed, filesPending, rmErr := internal.RemoveInstalledFiles(installDir, true)
			installPending := filesPending
			if rmErr != nil {
				cleanupFailed = true
				a.emit(70, internal.UIText("删除程序文件"), "warn",
					fmt.Sprintf(internal.UIText("已删除 %d 个文件，部分文件删除失败：%v"), removed, rmErr))
			} else if filesPending {
				a.emit(70, internal.UIText("删除程序文件"), "warn",
					fmt.Sprintf(internal.UIText("已删除 %d 个文件，其余占用文件已安排在重启后删除。"), removed))
			} else {
				a.emit(70, internal.UIText("删除程序文件"), "done",
					fmt.Sprintf(internal.UIText("已删除 %d 个程序文件及用户数据。"), removed))
			}

			// Remove the (now empty) install directory — guarded so it only
			// happens when nothing remains.
			if internal.DirExists(installDir) {
				removedDir, dirPending, dirErr := internal.RemoveInstalledDir(installDir)
				installPending = installPending || dirPending
				if dirErr != nil {
					cleanupFailed = true
					a.emit(70, internal.UIText("删除程序文件"), "warn",
						fmt.Sprintf(internal.UIText("安装目录删除失败：%v"), dirErr))
				} else if dirPending {
					a.emit(70, internal.UIText("删除程序文件"), "warn",
						internal.UIText("安装目录已验证安排在重启后删除。"))
				} else if removedDir {
					// A transient lock may have cleared during finalization. The
					// install tree is gone now, so stale pending-delete entries do
					// not require a reboot.
					installPending = false
				} else if !removedDir {
					cleanupFailed = true
					a.emit(70, internal.UIText("删除程序文件"), "warn",
						internal.UIText("安装目录仍有残留文件，且未能安排重启删除。"))
				}
			} else {
				installPending = false
			}
			rebootRequired = rebootRequired || installPending
		}
	} else {
		a.emit(70, internal.UIText("删除程序文件"), "done", "")
	}

	// Step 4: Remove shared runtime data under %ProgramData%\LockFace
	// (config.json, enrolled face database users.dat, logs, model cache). The
	// installer points DataPath at the install dir, so this directory only
	// exists when an older release used it as the default or the app ran
	// standalone — but on such machines it holds real data that must not
	// survive a full uninstall. Done before the registry key is deleted so the
	// data path is still resolvable if this ever switches back to registry.
	a.emit(70, internal.UIText("删除运行数据"), "running", "")
	removedData, dataPending, dataErr := internal.RemoveProgramData()
	rebootRequired = rebootRequired || dataPending
	if dataErr != nil {
		cleanupFailed = true
		a.emit(80, internal.UIText("删除运行数据"), "warn",
			fmt.Sprintf(internal.UIText("运行数据删除失败：%v"), dataErr))
	} else if dataPending {
		a.emit(80, internal.UIText("删除运行数据"), "warn", internal.UIText("运行数据已安排在重启后删除。"))
	} else if removedData {
		a.emit(80, internal.UIText("删除运行数据"), "done", internal.UIText("已删除运行数据目录。"))
	} else {
		a.emit(80, internal.UIText("删除运行数据"), "done", internal.UIText("无运行数据目录。"))
	}

	// Step 5: Clean registry — remove the whole HKLM\SOFTWARE\LockFace key.
	// The service writes runtime values (e.g. UserLoggedIn) that the installer
	// never created, so deleting only InstallPath/DataPath would leave the key
	// behind.
	a.emit(80, internal.UIText("清理注册表"), "running", "")
	if cleanupFailed {
		// Keep InstallPath so a custom install location can be found and
		// cleaned again after the failure is resolved. A default path is only
		// a fallback.
		a.emit(80, internal.UIText("清理注册表"), "warn", internal.UIText("保留安装路径，修复问题后可再次运行卸载。"))
	} else {
		if regErr := internal.DeleteRegKey(); regErr != nil {
			cleanupFailed = true
			a.emit(80, internal.UIText("清理注册表"), "warn", regErr.Error())
		} else if entryErr := internal.DeleteUninstallEntry(); entryErr != nil {
			cleanupFailed = true
			a.emit(80, internal.UIText("清理注册表"), "warn", entryErr.Error())
		} else if consentErr := internal.DeletePerUserConsentRecords(); consentErr != nil {
			// Best-effort per-user cleanup (PRIVACY.txt 12.4): a locked hive
			// only warns — the machine record is already gone.
			a.emit(80, internal.UIText("清理注册表"), "warn",
				fmt.Sprintf(internal.UIText("部分用户同意记录未删除：%v"), consentErr))
		} else {
			a.emit(90, internal.UIText("清理注册表"), "done", "")
		}
	}

	// Step 6: The slim uninstaller cannot delete its own running exe; a
	// detached hidden cmd removes it (and the emptied directory) after we
	// exit. Reboot-deletion of the same paths was already scheduled above as
	// the fallback, so a lost race is harmless.
	if uninstallerBuild {
		if exe, exeErr := os.Executable(); exeErr == nil {
			_ = internal.SelfDelete(exe)
		}
	}

	// Step 7: Notify complete
	a.emit(90, internal.UIText("完成"), "running", "")
	message := internal.UIText("卸载完成，登录界面已恢复为默认密码登录。程序文件、人脸数据和日志已全部删除。")
	status := "done"
	success := true
	if cleanupFailed {
		message = internal.UIText("卸载未完全完成：存在未删除且未能安排重启删除的项目。安装路径已保留，请查看上方错误后重试。")
		status = "fail"
		success = false
	} else if rebootRequired {
		message = internal.UIText("卸载操作已完成；部分被占用文件和目录已验证安排在重启 Windows 后删除。")
		status = "warn"
	}
	a.emit(100, internal.UIText("完成"), status, message)

	response := result(success, message)
	response["rebootRequired"] = rebootRequired
	return response
}

func result(success bool, message string) map[string]interface{} {
	return map[string]interface{}{
		"success": success,
		"message": message,
	}
}
