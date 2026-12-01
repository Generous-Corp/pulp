// SPDX-License-Identifier: MIT
package main

import (
	"bytes"
	"crypto/sha256"
	"encoding/json"
	"fmt"
	"os"
	"reflect"
	"strings"
	"testing"
)

func fixture(t *testing.T, name string) []byte {
	t.Helper()
	data, err := os.ReadFile("testdata/" + name)
	if err != nil {
		t.Fatal(err)
	}
	return data
}

func TestOriginalFormatsPreserveCanonicalAddresses(t *testing.T) {
	ccLSB, coarse, precise, blend := 46, 33, 2050, 4097
	wantModel := model{"Copper Current", "Aurora"}
	want := []mapping{
		{"cc7-27", `Shape, "coarse"`, "cc7", 27, nil, 0, 3, 101, &coarse, 7},
		{"nrpn-659", `Shape, "coarse"`, "nrpn", 659, nil, 0, 20, 9000, &precise, 0},
		{"cc14-14", "Blend", "cc14", 14, &ccLSB, 0, 0, 12000, &blend, 14},
	}
	csv, err := pencil(fixture(t, "aurora.csv"))
	if err != nil {
		t.Fatal(err)
	}
	if csv.Model != wantModel || !reflect.DeepEqual(csv.Mappings, want) || len(csv.External) != 0 {
		t.Fatalf("unexpected Pencil definition: %+v", csv)
	}
	for i := range want {
		want[i].Channel = 4
	}
	want[1].Bits = 14
	preset, err := electra(fixture(t, "aurora.epr"), wantModel.Manufacturer)
	if err != nil {
		t.Fatal(err)
	}
	if preset.Model != wantModel || !reflect.DeepEqual(preset.Mappings, want) ||
		!reflect.DeepEqual(preset.External, []string{"control 40 value curve: sysex requires external handling"}) {
		t.Fatalf("unexpected Electra definition: %+v", preset)
	}
}

func TestPencilRefusesMalformedMappings(t *testing.T) {
	input := fixture(t, "aurora.csv")
	for _, control := range []struct{ name, old, replacement, diagnostic string }{
		{"half NRPN", "5,19,20", "5,,20", "nrpn_lsb"},
		{"address limit", "5,19,20", "5,128,20", "nrpn_lsb"},
		{"value overflow", "20,9000,2050", "20,18446744073709551616,2050", "nrpn_max_value"},
		{"reversed range", "3,101,33", "110,101,33", "invalid wire range"},
		{"out-of-range default", "3,101,33", "3,101,2", "outside wire range"},
		{"address collision", "14,46", "27,59", "ambiguous"},
		{"nonstandard CC pair", "14,46", "14,47", "matching LSB"},
		{"ambiguous identity", "Aurora,Mix", "Other,Mix", "one manufacturer and device"},
		{"mapping absent", "14,46,0,12000,4097", ",,,,", "missing MIDI mapping"},
		{"duplicate header", "parameter_description", "parameter_name", "duplicate Pencil column"},
		{"invalid quoting", `"Shape, ""coarse"""`, `Shape "coarse"`, "bare"},
	} {
		t.Run(control.name, func(t *testing.T) {
			broken := replace(t, input, control.old, control.replacement)
			result, err := pencil(broken)
			if len(result.Mappings) != 0 || err == nil || !strings.Contains(err.Error(), control.diagnostic) {
				t.Fatalf("wanted refusal containing %q, got %+v, %v", control.diagnostic, result, err)
			}
		})
	}
}

func TestElectraRefusesInvalidOrExecutableInput(t *testing.T) {
	input := fixture(t, "aurora.epr")
	for _, control := range []struct{ name, old, replacement, diagnostic string }{
		{"wrong version", `"version": 3`, `"version": 2`, "version 3"},
		{"duplicate JSON field", `"version": 3`, `"version": 2, "version": 3`, "duplicate Electra JSON field"},
		{"unresolved device", `"deviceId": 11`, `"deviceId": 12`, "unresolved deviceId"},
		{"missing device", `"deviceId": 11,`, "", "unresolved deviceId"},
		{"duplicate control", `"id": 12`, `"id": 10`, "duplicate Electra control ID"},
		{"duplicate value", `"id": "fine"`, `"id": "amount"`, "duplicate value ID"},
		{"invalid channel", `"channel": 4`, `"channel": 17`, "channel must be"},
		{"unsigned overflow", `"parameterNumber": 659`, `"parameterNumber": 16384`, "parameterNumber outside"},
		{"fractional address", `"parameterNumber": 27`, `"parameterNumber": 27.0`, "parameterNumber outside"},
		{"wrong CC pair", `"parameterNumber": 14`, `"parameterNumber": 32`, "parameterNumber outside"},
		{"LSB first", `"bitWidth": 14`, `"bitWidth": 14, "lsbFirst": true`, "MSB-first"},
		{"script body", `"version": 3`, `"version": 3, "lua": "error('must never run')"`, "unsupported Electra script"},
		{"script hook", `"id": "fine"`, `"id": "fine", "function": "onChange"`, "unsupported Electra script"},
		{"script action", `"id": 10`, `"id": 10, "events": [{"actions": [{"type": "lua"}]}]`, "unsupported Electra script"},
		{"external file in numeric message", `"parameterNumber": 27`, `"parameterNumber": 27, "data": "../../file.lua"`, "unsupported data"},
		{"unrecognized operation", `"type": "cc7"`, `"type": "bulk-write"`, "unknown message type"},
	} {
		t.Run(control.name, func(t *testing.T) {
			broken := replace(t, input, control.old, control.replacement)
			result, err := electra(broken, "Copper Current")
			if len(result.Mappings) != 0 || err == nil || !strings.Contains(err.Error(), control.diagnostic) {
				t.Fatalf("wanted refusal containing %q, got %+v, %v", control.diagnostic, result, err)
			}
		})
	}
	for _, input := range [][]byte{
		append(append([]byte{}, input...), []byte("{}")...),
		[]byte(strings.Repeat("[", 33) + strings.Repeat("]", 33)),
		bytes.Repeat([]byte("x"), maxInput+1),
	} {
		if _, err := electra(input, "Copper Current"); err == nil {
			t.Fatal("malformed or over-budget document accepted")
		}
	}
}

func TestElectraDefaultsMissingMessageMaximumToWireLimit(t *testing.T) {
	for _, tc := range []struct {
		name, kind, messageFields string
		wantMax                   int
	}{
		{"CC7", "cc7", "", 127},
		{"CC14", "cc14", "", 16383},
		{"NRPN", "nrpn", "", 16383},
		{"7-bit NRPN", "nrpn", `, "bitWidth": 7`, 127},
		{"explicit zero", "cc7", `, "max": 0`, 0},
	} {
		t.Run(tc.name, func(t *testing.T) {
			input := fmt.Sprintf(`{
				"version": 3, "devices": [{"id": 1, "name": "Aurora"}],
				"controls": [{"id": 1, "type": "fader", "name": "Shape", "values": [{
					"id": "amount", "message": {"type": %q, "deviceId": 1, "parameterNumber": 1%s}
				}]}]
			}`, tc.kind, tc.messageFields)
			result, err := electra([]byte(input), "Copper Current")
			if err != nil || len(result.Mappings) != 1 || result.Mappings[0].Max != tc.wantMax {
				t.Fatalf("wanted one mapping with max %d, got %+v, %v", tc.wantMax, result, err)
			}
		})
	}
}

func replace(t *testing.T, input []byte, old, replacement string) []byte {
	t.Helper()
	if !bytes.Contains(input, []byte(old)) {
		t.Fatalf("test mutation could not find %q", old)
	}
	return bytes.Replace(input, []byte(old), []byte(replacement), 1)
}

func TestCommandPinsInputAndProducesDeterministicPackageAndReceipt(t *testing.T) {
	for _, tc := range []struct {
		format, file, pin string
		channel           int
	}{
		{"pencil-csv", "aurora.csv", "abf068c7a9187251fec6b4145e7e5923767a5ea4f6215f6e7be5c2c4be3d0bc1", 0},
		{"electra-v3", "aurora.epr", "fca2aa68e85d51ddd677acc011de13f6e471079fb763c1f7a0ea781d46c02599", 4},
	} {
		t.Run(tc.format, func(t *testing.T) {
			args := []string{"-format", tc.format, "-input", "testdata/" + tc.file, "-sha256", tc.pin,
				"-id", "org.pulp.fixture.aurora", "-license", "MIT", "-attribution", "Pulp contributors"}
			if tc.format == "electra-v3" {
				args = append(args, "-manufacturer", "Copper Current")
			}
			command := func(args ...string) []byte {
				t.Helper()
				var stdout, stderr bytes.Buffer
				if err := run(args, &stdout, &stderr); err != nil || stderr.Len() != 0 {
					t.Fatalf("unexpected command failure: %v (%s)", err, &stderr)
				}
				return stdout.Bytes()
			}

			manifest := command(args...)
			if !bytes.Equal(manifest, command(args...)) {
				t.Fatal("identical inputs produced different manifest bytes")
			}

			var output devicePackage
			if err := json.Unmarshal(manifest, &output); err != nil {
				t.Fatal(err)
			}
			if output.ID != "org.pulp.fixture.aurora" || output.Revision != tc.pin ||
				output.Model != (model{"Copper Current", "Aurora"}) || len(output.Parameters) != 3 ||
				output.Parameters[1].Send != (parameterSend{Kind: "nrpn", Number: 659, Channel: tc.channel}) ||
				len(output.Operations) != 0 {
				t.Fatalf("unexpected manifest: %s", manifest)
			}
			var receipt importReceipt
			if err := json.Unmarshal(command(append(args, "-output", "receipt")...), &receipt); err != nil {
				t.Fatal(err)
			}
			if receipt.PackageSHA256 != fmt.Sprintf("%x", sha256.Sum256(manifest)) ||
				receipt.SourceSHA256 != tc.pin || receipt.Attribution != "Pulp contributors" ||
				receipt.License != "MIT" || !receipt.LocalImport || receipt.DistributionEligible {
				t.Fatalf("unexpected receipt: %+v", receipt)
			}

			var stdout, stderr bytes.Buffer
			args[5] = strings.Repeat("0", 64)
			if err := run(args, &stdout, &stderr); err == nil ||
				!strings.Contains(err.Error(), "does not match") || stdout.Len() != 0 {
				t.Fatalf("wrong SHA-256 must prevent output, got %s, %v", &stdout, err)
			}
			args[5] = tc.pin
			args[7] = "org.pulp/../../fixture"
			if err := run(args, &stdout, &stderr); err == nil ||
				!strings.Contains(err.Error(), "namespaced") || stdout.Len() != 0 {
				t.Fatalf("unsafe identifier must prevent output, got %s, %v", &stdout, err)
			}
		})
	}
}
