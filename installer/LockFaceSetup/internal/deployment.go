package internal

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
)

// Both trees live under the protected installation root, on the same volume.
// Never enumerate or back up live user data, logs or unknown files.
type deployment struct {
	root, work string
	changed    []replacement
}

type replacement struct {
	path, previous string
	installed      bool
}

func newDeployment(root string) (*deployment, error) {
	work, err := os.MkdirTemp(root, ".lockface-install-")
	if err != nil {
		return nil, err
	}
	return &deployment{root: root, work: work}, nil
}

func (d *deployment) stage() string { return filepath.Join(d.work, "new") }

func (d *deployment) replace(relative string, removeOnly bool) error {
	dst := filepath.Join(d.root, relative)
	change := replacement{path: dst}
	info, err := os.Lstat(dst)
	switch {
	case err == nil:
		if !info.Mode().IsRegular() {
			return fmt.Errorf("unexpected payload type: %s", dst)
		}
		change.previous = filepath.Join(d.work, fmt.Sprintf("old-%d", len(d.changed)))
		if err := os.Rename(dst, change.previous); err != nil {
			return err
		}
	case !os.IsNotExist(err):
		return err
	case removeOnly:
		return nil
	}
	d.changed = append(d.changed, change)
	if !removeOnly {
		if err := os.Rename(filepath.Join(d.stage(), relative), dst); err != nil {
			return err
		}
		d.changed[len(d.changed)-1].installed = true
	}
	return nil
}

func (d *deployment) validate() error {
	paths := PayloadManifestRootFiles()
	for _, name := range PayloadManifestModelFiles() {
		paths = append(paths, filepath.Join("models", name))
	}
	for _, name := range paths {
		info, err := os.Lstat(filepath.Join(d.stage(), name))
		if err != nil {
			return err
		}
		if !info.Mode().IsRegular() || info.Size() == 0 {
			return fmt.Errorf("invalid staged payload: %s", name)
		}
	}
	return nil
}

func (d *deployment) publish() error {
	models := filepath.Join(d.root, "models")
	if err := os.MkdirAll(models, 0755); err != nil {
		return err
	}
	if info, err := os.Lstat(models); err != nil || !info.IsDir() || info.Mode()&os.ModeSymlink != 0 {
		return fmt.Errorf("invalid models directory: %s", models)
	}
	for _, name := range PayloadManifestRootFiles() {
		if err := d.replace(name, false); err != nil {
			return err
		}
	}
	for _, name := range PayloadManifestModelFiles() {
		if err := d.replace(filepath.Join("models", name), false); err != nil {
			return err
		}
	}
	for _, name := range legacyModelFiles {
		if err := d.replace(filepath.Join("models", name), true); err != nil {
			return err
		}
	}
	return nil
}

// Keep the recovery directory when any restore fails. A retry skips changes
// already reverted, including a failed rename after successful removal.
func (d *deployment) restore() error {
	var failures []error
	for i := len(d.changed) - 1; i >= 0; i-- {
		item := &d.changed[i]
		if item.installed {
			if err := os.Remove(item.path); err != nil && !os.IsNotExist(err) {
				failures = append(failures, err)
				continue
			}
			item.installed = false
		}
		if item.previous != "" {
			if err := os.Rename(item.previous, item.path); err != nil {
				failures = append(failures, err)
				continue
			}
			item.previous = ""
		}
	}
	return errors.Join(failures...)
}

func (d *deployment) cleanup() error {
	return os.RemoveAll(d.work)
}
