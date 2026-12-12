package internal

import (
	"errors"
	"os"
	"path/filepath"
	"testing"
	"testing/fstest"

	"golang.org/x/sys/windows"
	"golang.org/x/sys/windows/svc"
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

type uninstallServiceStub struct {
	state            svc.State
	stopErr          error
	stopped, deleted bool
}

func (s *uninstallServiceStub) Query() (svc.Status, error) { return svc.Status{State: s.state}, nil }
func (s *uninstallServiceStub) Control(cmd svc.Cmd) (svc.Status, error) {
	if cmd != svc.Stop {
		return svc.Status{}, errors.New("unexpected control")
	}
	s.stopped = true
	if s.stopErr == nil {
		s.state = svc.Stopped
	}
	return svc.Status{State: s.state}, s.stopErr
}
func (s *uninstallServiceStub) Delete() error {
	s.deleted = true
	if s.state != svc.Stopped {
		return errors.New("still running")
	}
	return nil
}

func TestUninstallWaitsForStop(t *testing.T) {
	s := &uninstallServiceStub{state: svc.Running, stopErr: errors.New("stop failed")}
	if !errors.Is(deleteStoppedService(s), s.stopErr) || s.deleted {
		t.Fatal("deleted after failed stop")
	}
	s.stopErr = nil
	if err := deleteStoppedService(s); err != nil || !s.stopped || !s.deleted {
		t.Fatal("stop and delete", err)
	}
	s = &uninstallServiceStub{state: svc.Stopped}
	if err := deleteStoppedService(s); err != nil || s.stopped || !s.deleted {
		t.Fatal("already stopped", err)
	}
}

func TestUninstallOnlyCurrentProgramData(t *testing.T) {
	root := t.TempDir()
	t.Setenv("ProgramData", root)
	for _, name := range []string{"LockFace", "FaceLogin"} {
		putFile(t, filepath.Join(root, name, "data", "marker"), "test")
	}
	if removed, pending, err := RemoveProgramData(); err != nil || !removed || pending {
		t.Fatal(removed, pending, err)
	}
	if DirExists(filepath.Join(root, "LockFace")) {
		t.Fatal("current data not removed")
	}
	wantFile(t, filepath.Join(root, "FaceLogin", "data", "marker"), "test")
}
