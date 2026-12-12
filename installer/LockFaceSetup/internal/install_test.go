package internal

import (
	"errors"
	"fmt"
	"os"
	"strings"
	"testing"
	"time"

	"golang.org/x/sys/windows/registry"
)

func noProgress(int, string, string, string) {}

func TestInstallFailureOrder(t *testing.T) {
	names := []string{"files", "paths", "COM", "service"}
	for fail := 0; fail <= len(names); fail++ {
		var history []string
		var steps []installStep
		for i, name := range names {
			steps = append(steps, installStep{name: name, apply: func() error {
				history = append(history, name)
				if i == fail {
					return errors.New("injected failure")
				}
				return nil
			}, undo: func() error { history = append(history, "-"+name); return nil }})
		}
		keep, err := runInstall(steps, noProgress, func() error {
			history = append(history, "resume")
			return nil
		}, "recovery")
		if keep || (err != nil) != (fail < len(names)) {
			t.Fatalf("step %d: %v", fail, err)
		}
		want := append([]string{}, names[:min(fail+1, len(names))]...)
		if fail < len(names) {
			for j := fail; j >= 0; j-- {
				want = append(want, "-"+names[j])
			}
			want = append(want, "resume")
		}
		if fmt.Sprint(want) != fmt.Sprint(history) {
			t.Fatalf("want %v, got %v", want, history)
		}
	}
}

func TestRecoveryFailureRetainsBackupAndDoesNotRestart(t *testing.T) {
	for _, stopFailed := range []bool{false, true} {
		filesTouched := false
		steps := []installStep{
			{name: "files", apply: func() error { return nil }, undo: func() error { filesTouched = true; return errors.New("restore failed") }},
			{name: "service", apply: func() error { return errors.New("start failed") }, undo: func() error {
				if stopFailed {
					return errors.New("stop failed")
				}
				return nil
			}, stopOnUndoFailure: true},
		}
		keep, err := runInstall(steps, noProgress, func() error { t.Fatal("unsafe restart"); return nil }, "backup-path")
		if !keep || err == nil || !strings.Contains(err.Error(), "backup-path") || filesTouched == stopFailed {
			t.Fatalf("incorrect recovery: %v", err)
		}
	}
}

func TestRestoreSetupValues(t *testing.T) {
	// Isolated per-user fixture, no provider registration or SCM changes.
	path := fmt.Sprintf("Software\\LockFaceTest-%d-%d", os.Getpid(), time.Now().UnixNano())
	const root = registry.CURRENT_USER
	k, _, err := registry.CreateKey(root, path, registry.ALL_ACCESS)
	if err != nil {
		t.Fatal(err)
	}
	defer registry.DeleteKey(root, path)
	defer k.Close()
	if err = k.SetStringValue("existing", "old"); err != nil {
		t.Fatal(err)
	}
	child := path + "\\child"
	defer registry.DeleteKey(root, child)
	locations := []regLocation{{root, path, "existing"}, {root, path, "new"}, {root, child, ""}, {root, child, "thread"}}
	saved, err := saveValues(locations)
	if err != nil {
		t.Fatal(err)
	}
	for _, loc := range locations {
		key, _, e := registry.CreateKey(root, loc.path, registry.ALL_ACCESS)
		if e != nil {
			t.Fatal(e)
		}
		e = key.SetStringValue(loc.name, "changed")
		key.Close()
		if e != nil {
			t.Fatal(e)
		}
	}
	if err = restoreValues(saved); err != nil {
		t.Fatal(err)
	}
	now, err := saveValues(locations)
	if err != nil || fmt.Sprint(now) != fmt.Sprint(saved) {
		t.Fatalf("restore: %v %v", now, err)
	}
}
