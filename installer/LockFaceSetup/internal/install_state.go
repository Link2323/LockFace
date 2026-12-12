package internal

import (
	"errors"
	"fmt"
	"time"

	"golang.org/x/sys/windows"
	"golang.org/x/sys/windows/registry"
	"golang.org/x/sys/windows/svc"
	"golang.org/x/sys/windows/svc/mgr"
)

// Snapshot exactly the values written by setup and DllRegisterServer. Never
// unregister a prior installation or load a DLL from a registry-provided path.
type regLocation struct {
	root       registry.Key
	path, name string
}

type savedValue struct {
	regLocation
	text                string
	present, keyPresent bool
}

func setupValues() []regLocation {
	var values []regLocation
	for _, name := range []string{"InstallPath", "DataPath", RegConsentVersion, RegConsentTime} {
		values = append(values, regLocation{registry.LOCAL_MACHINE, "SOFTWARE\\LockFace", name})
	}
	return values
}

func providerValues() []regLocation {
	const clsid = "CLSID\\" + clsidCredentialProvider
	const inproc = clsid + "\\InprocServer32"
	const cp = "SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Authentication\\Credential Providers\\" + clsidCredentialProvider
	return []regLocation{{registry.CLASSES_ROOT, clsid, ""},
		{registry.CLASSES_ROOT, inproc, ""},
		{registry.CLASSES_ROOT, inproc, "ThreadingModel"},
		{registry.LOCAL_MACHINE, cp, ""}}
}

func saveValues(locations []regLocation) ([]savedValue, error) {
	var values []savedValue
	for _, loc := range locations {
		v := savedValue{regLocation: loc}
		key, err := registry.OpenKey(loc.root, loc.path, registry.QUERY_VALUE)
		if err == nil {
			v.keyPresent = true
			text, kind, readErr := key.GetStringValue(loc.name)
			key.Close()
			if readErr == nil {
				if kind != registry.SZ {
					return nil, fmt.Errorf("unexpected registry type at %s", loc.path)
				}
				v.present, v.text = true, text
			} else if !errors.Is(readErr, registry.ErrNotExist) {
				return nil, readErr
			}
		} else if !errors.Is(err, registry.ErrNotExist) {
			return nil, err
		}
		values = append(values, v)
	}
	return values, nil
}

func restoreValues(values []savedValue) error {
	var failures []error
	for i := len(values) - 1; i >= 0; i-- {
		v := values[i]
		key, err := registry.OpenKey(v.root, v.path, registry.SET_VALUE|registry.QUERY_VALUE)
		if errors.Is(err, registry.ErrNotExist) && !v.present {
			continue
		}
		if err != nil {
			failures = append(failures, err)
			continue
		}
		if v.present {
			err = key.SetStringValue(v.name, v.text)
		} else {
			err = key.DeleteValue(v.name)
			if errors.Is(err, registry.ErrNotExist) {
				err = nil
			}
		}
		info, statErr := key.Stat()
		key.Close()
		if err == nil && !v.keyPresent && statErr == nil && info.ValueCount == 0 && info.SubKeyCount == 0 {
			err = registry.DeleteKey(v.root, v.path)
		}
		if err != nil {
			failures = append(failures, fmt.Errorf("%s: %w", v.path, err))
		}
	}
	return errors.Join(failures...)
}

type previousService struct {
	service  *mgr.Service
	created  *mgr.Service
	config   mgr.Config
	running  bool
	actions  []mgr.RecoveryAction
	reset    uint32
	nonCrash bool
}

func inspectService() (*previousService, error) {
	m, err := mgr.Connect()
	if err != nil {
		return nil, err
	}
	defer m.Disconnect()
	s, err := m.OpenService(SERVICE_NAME)
	if errors.Is(err, windows.ERROR_SERVICE_DOES_NOT_EXIST) {
		return &previousService{}, nil
	}
	if err != nil {
		return nil, err
	}
	p := &previousService{service: s}
	defer func() {
		if err != nil {
			s.Close()
		}
	}()
	status, err := s.Query()
	if err != nil {
		return nil, err
	}
	if status.State != svc.Running && status.State != svc.Stopped {
		err = fmt.Errorf("SCM state %d", status.State)
		return nil, err
	}
	p.running = status.State == svc.Running
	if p.config, err = s.Config(); err != nil {
		return nil, err
	}
	if p.actions, err = s.RecoveryActions(); err != nil {
		return nil, err
	}
	if p.reset, err = s.ResetPeriod(); err != nil {
		return nil, err
	}
	if p.nonCrash, err = s.RecoveryActionsOnNonCrashFailures(); err != nil {
		return nil, err
	}
	return p, nil
}

func waitState(s serviceControl, target svc.State) error {
	deadline := time.Now().Add(30 * time.Second)
	for {
		st, err := s.Query()
		if err != nil {
			return err
		}
		if st.State == target {
			return nil
		}
		if target == svc.Running && st.State == svc.Stopped {
			return fmt.Errorf("SCM stopped (%d/%d)", st.Win32ExitCode, st.ServiceSpecificExitCode)
		}
		if time.Now().After(deadline) {
			return fmt.Errorf("SCM timeout (%d)", st.State)
		}
		time.Sleep(100 * time.Millisecond)
	}
}

func stopForUpdate(s *mgr.Service) error {
	if s == nil {
		return nil
	}
	return stopService(s)
}

func stopService(s serviceControl) error {
	st, err := s.Query()
	if err != nil {
		return err
	}
	if st.State == svc.Stopped {
		return nil
	}
	if st.State != svc.StopPending {
		if _, err = s.Control(svc.Stop); err != nil && !errors.Is(err, windows.ERROR_SERVICE_NOT_ACTIVE) {
			return err
		}
	}
	return waitState(s, svc.Stopped)
}

func (p *previousService) restore(changed bool) error {
	if p.service == nil {
		return nil
	}
	s := p.service
	if changed {
		if err := s.UpdateConfig(p.config); err != nil {
			return err
		}
		var err error
		if len(p.actions) == 0 {
			err = s.ResetRecoveryActions()
		} else {
			err = s.SetRecoveryActions(p.actions, p.reset)
		}
		if err != nil {
			return err
		}
		if err = s.SetRecoveryActionsOnNonCrashFailures(p.nonCrash); err != nil {
			return err
		}
	}
	if !p.running {
		return nil
	}
	if err := s.Start(); err != nil && !errors.Is(err, windows.ERROR_SERVICE_ALREADY_RUNNING) {
		return err
	}
	return waitState(s, svc.Running)
}

func (p *previousService) close() {
	if p.service != nil {
		p.service.Close()
	}
	if p.created != nil {
		p.created.Close()
	}
}

func (p *previousService) undoStart() error {
	if p.created == nil {
		return stopForUpdate(p.service)
	}
	if err := stopForUpdate(p.created); err != nil {
		return err
	}
	if err := p.created.Delete(); err != nil {
		return err
	}
	p.created.Close()
	p.created = nil
	return waitForServiceGone(SERVICE_NAME)
}
