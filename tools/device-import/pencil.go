// SPDX-License-Identifier: MIT
package main

import (
	"bytes"
	"encoding/csv"
	"fmt"
	"io"
	"strconv"
	"strings"
)

var pencilFields = []string{
	"manufacturer", "device", "section", "parameter_name", "parameter_description",
	"cc_msb", "cc_lsb", "cc_min_value", "cc_max_value", "cc_default_value",
	"nrpn_msb", "nrpn_lsb", "nrpn_min_value", "nrpn_max_value", "nrpn_default_value",
	"orientation", "notes", "usage",
}

func pencil(data []byte) (definition, error) {
	var result definition
	if err := validateInput(data); err != nil {
		return result, err
	}
	reader := csv.NewReader(bytes.NewReader(bytes.TrimPrefix(data, []byte("\xef\xbb\xbf"))))
	reader.FieldsPerRecord = len(pencilFields)
	header, err := reader.Read()
	if err != nil {
		return result, fmt.Errorf("read Pencil header: %w", err)
	}
	columns := make(map[string]int, len(header))
	for i, name := range header {
		if _, exists := columns[name]; exists {
			return result, fmt.Errorf("duplicate Pencil column %q", name)
		}
		columns[name] = i
	}
	for _, field := range pencilFields {
		if _, exists := columns[field]; !exists {
			return result, fmt.Errorf("missing Pencil column %q", field)
		}
	}
	for {
		row, err := reader.Read()
		if err == io.EOF {
			break
		}
		if err != nil {
			return definition{}, err
		}
		line, _ := reader.FieldPos(0)
		field := func(name string) string { return strings.TrimSpace(row[columns[name]]) }
		if err := pencilRow(&result, field); err != nil {
			return definition{}, fmt.Errorf("Pencil line %d: %w", line, err)
		}
	}
	if len(result.Mappings) == 0 {
		return definition{}, fmt.Errorf("Pencil input contains no mappings")
	}
	return result, nil
}

func pencilRow(d *definition, field func(string) string) error {
	identity := model{field("manufacturer"), field("device")}
	name := field("parameter_name")
	if !label(identity.Manufacturer) || !label(identity.Name) || !label(name) {
		return fmt.Errorf("invalid manufacturer, device or parameter name")
	}
	if len(d.Mappings) > 0 && identity != d.Model {
		return fmt.Errorf("Pencil rows must name one manufacturer and device")
	}
	d.Model = identity
	before := len(d.Mappings)
	for _, prefix := range []string{"cc", "nrpn"} {
		msb, lsb := field(prefix+"_msb"), field(prefix+"_lsb")
		minimum, maximum := field(prefix+"_min_value"), field(prefix+"_max_value")
		defaultValue := field(prefix + "_default_value")
		if msb == "" && lsb == "" && minimum == "" && maximum == "" && defaultValue == "" {
			continue
		}
		mapping, err := pencilMapping(prefix, name, msb, lsb, minimum, maximum, defaultValue)
		if err != nil {
			return err
		}
		if err := d.add(mapping); err != nil {
			return err
		}
	}
	if len(d.Mappings) == before {
		return fmt.Errorf("missing MIDI mapping")
	}
	return nil
}

func pencilMapping(prefix, name, msb, lsb, minimum, maximum, defaultValue string) (mapping, error) {
	m := mapping{Kind: "cc7", Label: name, Bits: 7}
	high, err := decimal(msb, prefix+"_msb", 127)
	if err != nil {
		return m, err
	}
	m.Number = high
	if prefix == "nrpn" || lsb != "" {
		low, err := decimal(lsb, prefix+"_lsb", 127)
		if err != nil {
			return m, err
		}
		if prefix == "nrpn" {
			// The selector address and the Data Entry width are independent.
			m.Kind, m.Number, m.Bits = "nrpn", high*128+low, 0
		} else {
			m.Kind, m.LSB, m.Bits = "cc14", &low, 14
			if high > 31 || low != high+32 {
				return m, fmt.Errorf("CC14 requires an MSB controller 0–31 and its matching LSB controller")
			}
		}
	}
	limit := 16383
	if m.Kind == "cc7" {
		limit = 127
	}
	m.Min, err = decimal(minimum, prefix+"_min_value", limit)
	if err != nil {
		return m, err
	}
	m.Max, err = decimal(maximum, prefix+"_max_value", limit)
	if err != nil {
		return m, err
	}
	if defaultValue != "" {
		value, err := decimal(defaultValue, prefix+"_default_value", limit)
		if err != nil {
			return m, err
		}
		m.Default = &value
	}
	m.ID = fmt.Sprintf("%s-%d", m.Kind, m.Number)
	return m, m.validateRange(limit)
}

func decimal(value, field string, limit int) (int, error) {
	if value != "" && strings.IndexFunc(value, func(r rune) bool { return r < '0' || r > '9' }) == -1 {
		if result, err := strconv.Atoi(value); err == nil && result <= limit {
			return result, nil
		}
	}
	return 0, fmt.Errorf("%s must be a decimal integer between 0 and %d", field, limit)
}
