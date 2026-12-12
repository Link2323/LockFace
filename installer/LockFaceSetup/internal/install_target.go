package internal

import (
	"os"
	"path/filepath"
	"strings"

	"golang.org/x/sys/windows"
)

// Check before MkdirAll or recursive ACL operations. Keep the same directory
// naming rule as uninstall so a new installation can always be removed.
func validInstallTarget(root string) bool {
	if !filepath.IsAbs(root) || len(filepath.VolumeName(root)) != 2 ||
		!strings.Contains(strings.ToLower(filepath.Base(root)), "lockface") ||
		strings.Contains(root[2:], ":") {
		return false
	}
	system, err := windows.GetWindowsDirectory()
	if err != nil {
		return false
	}
	systemInfo, err := os.Stat(system)
	if err != nil {
		return false
	}
	for p := root; filepath.Dir(p) != p; p = filepath.Dir(p) {
		if strings.HasSuffix(p, ".") || strings.HasSuffix(p, " ") || strings.EqualFold(p, system) {
			return false
		}
		info, err := os.Lstat(p)
		if os.IsNotExist(err) {
			continue
		}
		if err != nil || !info.IsDir() || info.Mode()&os.ModeSymlink != 0 {
			return false
		}
		if os.SameFile(info, systemInfo) {
			return false
		}
	}
	// Do not traverse junctions or symbolic links during recursive ACL changes.
	if _, err := os.Lstat(root); os.IsNotExist(err) {
		return true
	}
	entries, err := os.ReadDir(root)
	if err != nil || (len(entries) > 0 && !IsSafeInstallDir(root)) {
		return false
	}
	return filepath.WalkDir(root, func(path string, entry os.DirEntry, err error) error {
		if err != nil {
			return err
		}
		ptr, err := windows.UTF16PtrFromString(path)
		if err != nil {
			return err
		}
		flags, err := windows.GetFileAttributes(ptr)
		if err != nil {
			return err
		}
		if flags&windows.FILE_ATTRIBUTE_REPARSE_POINT != 0 {
			return os.ErrInvalid
		}
		return nil
	}) == nil
}
