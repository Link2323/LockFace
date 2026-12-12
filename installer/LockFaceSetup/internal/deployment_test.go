package internal

import (
	"os"
	"path/filepath"
	"testing"
)

func putFile(t *testing.T, path, value string) {
	t.Helper()
	if err := os.MkdirAll(filepath.Dir(path), 0755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, []byte(value), 0600); err != nil {
		t.Fatal(err)
	}
}

func wantFile(t *testing.T, path, value string) {
	t.Helper()
	data, err := os.ReadFile(path)
	if err != nil || string(data) != value {
		t.Fatalf("%s = %q, %v", path, data, err)
	}
}

func TestDeploymentRecovery(t *testing.T) {
	for _, upgrade := range []bool{false, true} {
		root := t.TempDir()
		d, err := newDeployment(root)
		if err != nil {
			t.Fatal(err)
		}
		names := PayloadManifestRootFiles()
		for _, name := range PayloadManifestModelFiles() {
			names = append(names, filepath.Join("models", name))
		}
		for _, name := range names {
			putFile(t, filepath.Join(d.stage(), name), "new")
			if upgrade {
				putFile(t, filepath.Join(root, name), "old")
			}
		}
		legacy := filepath.Join(root, "models", legacyModelFiles[0])
		putFile(t, legacy, "legacy")
		keep := []string{"data/users.dat", "data/config.json", "camera_tune.state", "notes.txt"}
		for _, name := range keep {
			putFile(t, filepath.Join(root, name), "keep")
		}
		if err := d.validate(); err != nil {
			t.Fatal(err)
		}
		if err := d.publish(); err != nil {
			t.Fatal(err)
		}
		for _, name := range names {
			wantFile(t, filepath.Join(root, name), "new")
		}
		if _, err := os.Stat(legacy); !os.IsNotExist(err) {
			t.Fatal("old model still deployed")
		}
		if err := d.restore(); err != nil {
			t.Fatal(err)
		}
		if err := d.restore(); err != nil {
			t.Fatal(err)
		}
		if err := d.cleanup(); err != nil {
			t.Fatal(err)
		}
		for _, name := range names {
			path := filepath.Join(root, name)
			if upgrade {
				wantFile(t, path, "old")
			} else if _, err := os.Stat(path); !os.IsNotExist(err) {
				t.Fatal(path)
			}
		}
		for _, name := range keep {
			wantFile(t, filepath.Join(root, name), "keep")
		}
		wantFile(t, legacy, "legacy")
	}
}

func TestPartialPublishRestoresDisplacedFile(t *testing.T) {
	root := t.TempDir()
	d, err := newDeployment(root)
	if err != nil {
		t.Fatal(err)
	}
	names := PayloadManifestRootFiles()
	putFile(t, filepath.Join(d.stage(), names[0]), "new")
	path := filepath.Join(root, names[1])
	putFile(t, path, "old")
	if err := d.validate(); err == nil {
		t.Fatal("preflight missed missing file")
	}
	if err := d.publish(); err == nil {
		t.Fatal("missing staged file must fail")
	}
	if err := d.restore(); err != nil {
		t.Fatal(err)
	}
	wantFile(t, path, "old")
	if _, err := os.Stat(filepath.Join(root, names[0])); !os.IsNotExist(err) {
		t.Fatal("partial payload remained")
	}
}
