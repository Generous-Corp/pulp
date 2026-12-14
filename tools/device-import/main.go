// SPDX-License-Identifier: MIT
package main

import (
	"encoding/hex"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"net/url"
	"os"
	"regexp"
	"strings"
)

const importerVersion = "1.0.0"
const maxPackage = 64 * 1024

var packageID = regexp.MustCompile(`^[a-z][a-z0-9-]*(\.[a-z][a-z0-9-]*)+$`)

type importOptions struct {
	format       string
	input        string
	id           string
	manufacturer string
	pin          string
	origin       string
	license      string
	attribution  string
	output       string
}

func main() {
	if err := run(os.Args[1:], os.Stdout, os.Stderr); err != nil {
		fmt.Fprintln(os.Stderr, "device import:", err)
		os.Exit(1)
	}
}

func run(args []string, stdout, stderr io.Writer) error {
	var o importOptions
	flags := flag.NewFlagSet("device-import", flag.ContinueOnError)
	flags.SetOutput(stderr)
	flags.StringVar(&o.format, "format", "", "pencil-csv or electra-v3")
	flags.StringVar(&o.input, "input", "", "local source file")
	flags.StringVar(&o.id, "id", "", "reviewed namespaced package ID")
	flags.StringVar(&o.manufacturer, "manufacturer", "", "manufacturer for an Electra preset")
	flags.StringVar(&o.pin, "sha256", "", "expected SHA-256 of the exact source bytes")
	flags.StringVar(&o.origin, "origin", "", "optional HTTPS source URL for attribution")
	flags.StringVar(&o.license, "license", "NOASSERTION", "license or permission claimed for the input")
	flags.StringVar(&o.attribution, "attribution", "", "author or copyright attribution")
	flags.StringVar(&o.output, "output", "package", "package or receipt")
	if err := flags.Parse(args); err != nil {
		if err == flag.ErrHelp {
			return nil
		}
		return err
	}
	if flags.NArg() != 0 || o.input == "" || len(o.id) > maxLabel || !packageID.MatchString(o.id) {
		return fmt.Errorf("expected a local -input and a namespaced -id")
	}
	if o.format != "pencil-csv" && o.format != "electra-v3" {
		return fmt.Errorf("-format must be pencil-csv or electra-v3")
	}
	if o.output != "package" && o.output != "receipt" {
		return fmt.Errorf("-output must be package or receipt")
	}
	if pin, err := hex.DecodeString(o.pin); err != nil || len(pin) != 32 || strings.ToLower(o.pin) != o.pin {
		return fmt.Errorf("-sha256 must be 64 lowercase hexadecimal digits")
	}
	if !label(o.license) || o.attribution != "" && !label(o.attribution) {
		return fmt.Errorf("invalid source license or attribution")
	}
	if o.origin != "" {
		source, err := url.Parse(o.origin)
		if err != nil || source.Scheme != "https" || source.Hostname() == "" || source.User != nil ||
			len(o.origin) > 256 {
			return fmt.Errorf("-origin must be an HTTPS URL without credentials")
		}
	}
	if o.format == "pencil-csv" && o.manufacturer != "" {
		return fmt.Errorf("Pencil identity comes from the CSV")
	}
	data, err := readInput(o.input)
	if err != nil {
		return err
	}
	if digest(data) != o.pin {
		return fmt.Errorf("input SHA-256 does not match -sha256")
	}
	var d definition
	switch o.format {
	case "pencil-csv":
		d, err = pencil(data)
	case "electra-v3":
		d, err = electra(data, o.manufacturer)
	}
	if err != nil {
		return err
	}
	manifest, err := encodeJSON(newPackage(o, d))
	if err != nil {
		return err
	}
	if len(manifest) > maxPackage {
		return fmt.Errorf("compiled package exceeds %d bytes", maxPackage)
	}
	result := manifest
	if o.output == "receipt" {
		result, err = encodeJSON(newReceipt(o, d, digest(manifest)))
		if err != nil {
			return err
		}
	}
	_, err = stdout.Write(result)
	return err
}

func encodeJSON(value any) ([]byte, error) {
	data, err := json.Marshal(value)
	if err != nil {
		return nil, err
	}
	return append(data, '\n'), nil
}
