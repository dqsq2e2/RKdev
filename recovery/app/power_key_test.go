package main

import (
	"bytes"
	"encoding/binary"
	"errors"
	"io"
	"syscall"
	"testing"
)

func TestWaitPowerKey(t *testing.T) {
	type event struct {
		kind, code uint16
		value      int32
	}
	down, up, repeat := event{1, 116, 1}, event{1, 116, 0}, event{1, 116, 2}
	drop, report := event{0, 3, 0}, event{0, 0, 0}
	for _, tt := range []struct {
		name   string
		events []event
		want   error
	}{
		{"complete press", []event{down, repeat, up}, nil},
		{"release from before startup", []event{repeat, up}, io.EOF},
		{"non-power key", []event{{1, 28, 1}, up}, io.EOF},
		{"dropped press", []event{down, drop, down, report, up}, io.EOF},
		{"press after dropped data", []event{down, drop, report, up, down, up}, nil},
	} {
		t.Run(tt.name, func(t *testing.T) {
			var input bytes.Buffer
			for _, e := range tt.events {
				packet := struct {
					Time  syscall.Timeval
					Type  uint16
					Code  uint16
					Value int32
				}{Type: e.kind, Code: e.code, Value: e.value}
				if err := binary.Write(&input, binary.NativeEndian, packet); err != nil {
					t.Fatal(err)
				}
			}
			if err := waitPowerKey(&input); !errors.Is(err, tt.want) {
				t.Fatalf("waitPowerKey returned %v, want %v", err, tt.want)
			}
		})
	}
}
