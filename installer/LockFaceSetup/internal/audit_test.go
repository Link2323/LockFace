package internal

import (
	"golang.org/x/sys/windows"
	"os"
	"path/filepath"
	"testing"
	"testing/fstest"
)

func TestInstallBoundary(t *testing.T) {
	system, err := windows.GetWindowsDirectory()
	if err != nil {
		t.Fatal(err)
	}
	root := filepath.Join(t.TempDir(), "LockFace")
	for _, path := range []string{"LockFace", "C:\\", system, filepath.Join(system, "LockFace"), filepath.Dir(GetDefaultInstallDir()), root + ".", root + ":x"} {
		if validInstallTarget(path) {
			t.Errorf("accepted %q", path)
		}
	}
	if !validInstallTarget(root) {
		t.Fatal("rejected dedicated installation directory")
	}
	if err := os.Mkdir(root, 0755); err != nil || !validInstallTarget(root) {
		t.Fatal("empty directory refused", err)
	}
	if err := os.WriteFile(filepath.Join(root, "unrelated.txt"), nil, 0600); err != nil || validInstallTarget(root) {
		t.Fatal("unrelated directory accepted", err)
	}
	if err := os.WriteFile(filepath.Join(root, "LockFaceService.exe"), nil, 0600); err != nil || !validInstallTarget(root) {
		t.Fatal("upgrade directory refused", err)
	}
	const image = "LockFaceConsole.exe"
	if !matchesInstalledImage(root, image, filepath.Join(root, "lockfaceconsole.exe")) ||
		matchesInstalledImage(root, image, filepath.Join(root+"Other", image)) ||
		matchesInstalledImage("", image, filepath.Join(root, image)) {
		t.Fatal("unexpected process scope")
	}
}

func TestBinaryComparison(t *testing.T) {
	old := EmbeddedFS
	defer func() { EmbeddedFS = old }()
	EmbeddedFS = fstest.MapFS{"resources/app.exe": {Data: []byte("abc")}}
	root := t.TempDir()
	for _, content := range []string{"abc", "abd"} {
		if err := os.WriteFile(filepath.Join(root, "app.exe"), []byte(content), 0600); err != nil {
			t.Fatal(err)
		}
		if (verifyBinary(root, "app.exe") == nil) != (content == "abc") {
			t.Fatal("unexpected binary comparison")
		}
	}
}
