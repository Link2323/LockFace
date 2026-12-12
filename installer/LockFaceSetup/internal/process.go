package internal

import (
	"fmt"
	"path/filepath"
	"strings"
	"unsafe"

	"golang.org/x/sys/windows"
)

func matchesInstalledImage(root, name, image string) bool {
	return filepath.IsAbs(root) && filepath.Base(name) == name &&
		strings.EqualFold(filepath.Join(root, name), filepath.Clean(image))
}

// Query and terminate through the same handle, even if the PID is reused.
func StopInstalledProcesses(root, imageName string) (int, error) {
	snapshot, err := windows.CreateToolhelp32Snapshot(windows.TH32CS_SNAPPROCESS, 0)
	if err != nil {
		return 0, fmt.Errorf("enumerate processes: %w", err)
	}
	defer windows.CloseHandle(snapshot)

	killed := 0
	entry := windows.ProcessEntry32{Size: uint32(unsafe.Sizeof(windows.ProcessEntry32{}))}
	for err = windows.Process32First(snapshot, &entry); err == nil; err = windows.Process32Next(snapshot, &entry) {
		if !strings.EqualFold(windows.UTF16ToString(entry.ExeFile[:]), imageName) {
			continue
		}
		p, e := windows.OpenProcess(windows.PROCESS_QUERY_LIMITED_INFORMATION|windows.PROCESS_TERMINATE|windows.SYNCHRONIZE, false, entry.ProcessID)
		if e != nil {
			continue
		}
		buf := make([]uint16, 32768)
		size := uint32(len(buf))
		if windows.QueryFullProcessImageName(p, 0, &buf[0], &size) == nil &&
			matchesInstalledImage(root, imageName, windows.UTF16ToString(buf[:size])) &&
			windows.TerminateProcess(p, 1) == nil {
			killed++
			// TerminateProcess is asynchronous — the exe stays locked until
			// the process object is signalled. Bounded wait; a process that
			// somehow survives just falls back to the caller's error path.
			windows.WaitForSingleObject(p, 5000)
		}
		windows.CloseHandle(p)
	}
	return killed, nil
}
