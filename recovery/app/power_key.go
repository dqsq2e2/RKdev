package main

import (
	"encoding/binary"
	"io"
	"log"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"time"
)

func monitorPowerKey() {
	config, err := os.ReadFile("/etc/rkdev-power-key")
	if err != nil {
		if !os.IsNotExist(err) {
			log.Printf("[POWER] Cannot read power key configuration: %v", err)
		}
		return
	}
	phys := strings.TrimSpace(string(config))
	if phys == "" {
		return
	}

	for {
		paths, _ := filepath.Glob("/sys/class/input/event*")
		for _, path := range paths {
			source, err := os.ReadFile(filepath.Join(path, "device/phys"))
			if err != nil || strings.TrimSpace(string(source)) != phys {
				continue
			}
			device := filepath.Join("/dev/input", filepath.Base(path))
			input, err := os.Open(device)
			if err != nil {
				continue
			}
			log.Printf("[POWER] Listening on %s (%s)", device, phys)
			for waitPowerKey(input) == nil {
				if !releaseWriteMu.TryLock() {
					log.Print("[POWER] Ignoring power key during a write")
					continue
				}
				log.Print("[POWER] Shutdown requested by power key")
				if err := exec.Command("/sbin/poweroff").Run(); err != nil {
					log.Printf("[POWER] Cannot request shutdown: %v", err)
					releaseWriteMu.Unlock()
					continue
				}
				// Init will stop this process. Keep writes locked until then.
				input.Close()
				return
			}
			input.Close()
		}
		time.Sleep(time.Second)
	}
}

func waitPowerKey(input io.Reader) error {
	const (
		evSyn      = 0
		evKey      = 1
		synReport  = 0
		synDropped = 3
		keyPower   = 116
	)
	var event struct {
		Time  syscall.Timeval
		Type  uint16
		Code  uint16
		Value int32
	}
	var pressed, dropped bool
	for {
		if err := binary.Read(input, binary.NativeEndian, &event); err != nil {
			return err
		}
		if event.Type == evSyn && event.Code == synDropped {
			pressed, dropped = false, true
		}
		if dropped {
			if event.Type == evSyn && event.Code == synReport {
				dropped = false
			}
			continue
		}
		if event.Type != evKey || event.Code != keyPower {
			continue
		}
		if event.Value == 1 {
			pressed = true
		} else if event.Value == 0 && pressed {
			return nil
		}
	}
}
