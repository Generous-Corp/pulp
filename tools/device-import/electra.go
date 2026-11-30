// SPDX-License-Identifier: MIT
package main

import (
	"bytes"
	"encoding/json"
	"fmt"
	"io"
	"strconv"
	"strings"
)

type object map[string]any

func electra(data []byte, manufacturer string) (definition, error) {
	var result definition
	if !label(manufacturer) {
		return result, fmt.Errorf("Electra input requires an explicit manufacturer")
	}
	root, err := electraDocument(data)
	if err != nil {
		return result, err
	}
	_, projectVersion := root["schemaVersion"]
	if _, ok := integer(root["version"], 3, 3); !ok || projectVersion {
		return result, fmt.Errorf("expected an Electra firmware preset with version 3")
	}
	devices, _ := root["devices"].([]any)
	if len(devices) != 1 {
		return result, fmt.Errorf("expected exactly one Electra device")
	}
	device, ok := devices[0].(object)
	if !ok {
		return result, fmt.Errorf("invalid Electra device")
	}
	deviceID, ok := integer(device["id"], 1, 16383)
	name, _ := device["name"].(string)
	if !ok || !label(name) {
		return result, fmt.Errorf("invalid Electra device ID or name")
	}
	channel, err := optionalInteger(device, "channel", 1, 1, 16)
	if err != nil {
		return result, err
	}
	result.Model = model{Manufacturer: manufacturer, Name: name}
	for _, key := range []string{"patch", "messages"} {
		if value, present := device[key]; present && value != nil {
			if list, ok := value.([]any); !ok || len(list) > 0 {
				result.External = append(result.External, "device "+key+" require external handling")
			}
		}
	}
	controls, ok := root["controls"].([]any)
	if !ok || len(controls) == 0 || len(controls) > maxMappings {
		return definition{}, fmt.Errorf("invalid Electra control count")
	}
	seen := map[int]bool{}
	totalValues := 0
	for _, value := range controls {
		control, _ := value.(object)
		id, ok := integer(control["id"], 1, 16383)
		if !ok || seen[id] {
			return definition{}, fmt.Errorf("invalid or duplicate Electra control ID")
		}
		seen[id] = true
		values, _ := control["values"].([]any)
		totalValues += len(values)
		if totalValues > maxMappings {
			return definition{}, fmt.Errorf("Electra value budget exceeded")
		}
		if err := electraControl(&result, control, id, deviceID, channel); err != nil {
			return definition{}, fmt.Errorf("Electra control %d: %w", id, err)
		}
	}
	if groups, ok := root["groups"].([]any); ok && len(groups) > 0 {
		result.External = append(result.External, "group values require external handling")
	}
	if len(result.Mappings) == 0 {
		return definition{}, fmt.Errorf("Electra input contains no supported declarative mappings")
	}
	return result, nil
}

func electraControl(d *definition, control object, id, deviceID, channel int) error {
	name, _ := control["name"].(string)
	values, ok := control["values"].([]any)
	if !label(name) || !ok || len(values) == 0 {
		return fmt.Errorf("invalid control name or values")
	}
	controlType, _ := control["type"].(string)
	switch controlType {
	case "fader", "vfader", "knob", "adsr", "ahdsr", "adssr", "adr", "ar", "dx7envelope", "xypad":
	case "custom":
		return fmt.Errorf("unsupported Electra script-dependent custom control")
	case "list", "pad", "relative", "textBox", "macro":
		d.External = append(d.External, fmt.Sprintf("control %d: %s requires external handling", id, controlType))
		return nil
	default:
		return fmt.Errorf("missing or unknown control type")
	}
	for _, key := range []string{"events", "valueRefs"} {
		if list, ok := control[key].([]any); ok && len(list) > 0 {
			d.External = append(d.External, fmt.Sprintf("control %d %s require external handling", id, key))
		}
	}
	seen := map[string]bool{}
	for _, value := range values {
		entry, _ := value.(object)
		valueID, _ := entry["id"].(string)
		if !label(valueID) || seen[valueID] {
			return fmt.Errorf("invalid or duplicate value ID")
		}
		seen[valueID] = true
		message, ok := entry["message"].(object)
		if !ok {
			return fmt.Errorf("value %q is missing a message", valueID)
		}
		ref, ok := integer(message["deviceId"], 1, 16383)
		if !ok || ref != deviceID {
			return fmt.Errorf("value %q has an unresolved deviceId", valueID)
		}
		kind, _ := message["type"].(string)
		switch kind {
		case "cc7", "cc14", "nrpn":
			mapping, err := electraMapping(kind, name, channel, entry, message)
			if err != nil {
				return fmt.Errorf("value %q: %w", valueID, err)
			}
			if err := d.add(mapping); err != nil {
				return err
			}
		case "sysex", "virtual", "none", "rpn", "note", "program", "atpoly", "atchannel",
			"pitchbend", "spp", "start", "stop", "tune", "relcc", "macro":
			d.External = append(d.External, fmt.Sprintf("control %d value %s: %s requires external handling", id, valueID, kind))
		default:
			return fmt.Errorf("value %q has an unknown message type", valueID)
		}
	}
	return nil
}

func electraMapping(kind, name string, channel int, entry, message object) (mapping, error) {
	m := mapping{Kind: kind, Label: name, Channel: channel, Bits: 14}
	addressLimit := 16383
	switch kind {
	case "cc7":
		m.Bits, addressLimit = 7, 127
	case "cc14":
		addressLimit = 31
	}
	number, ok := integer(message["parameterNumber"], 0, addressLimit)
	if !ok {
		return m, fmt.Errorf("parameterNumber outside 0–%d", addressLimit)
	}
	m.ID = fmt.Sprintf("%s-%d", kind, number)
	m.Number = number
	if kind == "cc14" {
		lsb := number + 32
		m.LSB = &lsb
	}
	if order, present := message["lsbFirst"]; present && order != false {
		return m, fmt.Errorf("only MSB-first order is supported")
	}
	if sign, present := message["signMode"]; present && sign != "noSign" {
		return m, fmt.Errorf("unsupported signMode")
	}
	for _, key := range []string{"offValue", "onValue", "data", "direction", "relativeMode", "accelerated"} {
		if _, present := message[key]; present {
			return m, fmt.Errorf("unsupported %s on numeric message", key)
		}
	}
	bits, err := optionalInteger(message, "bitWidth", m.Bits, 7, 14)
	if err != nil {
		return m, err
	}
	if bits != m.Bits && !(kind == "nrpn" && bits == 7) {
		return m, fmt.Errorf("unsupported bitWidth %d for %s", bits, kind)
	}
	m.Bits = bits
	limit := (1 << bits) - 1
	m.Min, err = optionalInteger(message, "min", 0, 0, limit)
	if err != nil {
		return m, err
	}
	m.Max, err = optionalInteger(message, "max", limit, 0, limit)
	if err != nil {
		return m, err
	}
	if value, exists := entry["defaultValue"]; exists {
		minimum, err := optionalInteger(entry, "min", m.Min, -32768, 32767)
		if err != nil {
			return m, err
		}
		maximum, err := optionalInteger(entry, "max", m.Max, -32768, 32767)
		if err != nil {
			return m, err
		}
		defaultValue, ok := integer(value, m.Min, m.Max)
		if !ok || minimum != m.Min || maximum != m.Max {
			return m, fmt.Errorf("unsupported display-to-wire default mapping")
		}
		m.Default = &defaultValue
	}
	return m, m.validateRange(limit)
}

func integer(value any, min, max int) (int, bool) {
	number, ok := value.(json.Number)
	if !ok {
		return 0, false
	}
	result, err := strconv.Atoi(string(number))
	return result, err == nil && result >= min && result <= max
}

func optionalInteger(parent object, key string, fallback, min, max int) (int, error) {
	value, present := parent[key]
	if !present {
		return fallback, nil
	}
	result, ok := integer(value, min, max)
	if !ok {
		return 0, fmt.Errorf("%s must be an integer between %d and %d", key, min, max)
	}
	return result, nil
}

func electraDocument(data []byte) (object, error) {
	if err := validateInput(data); err != nil {
		return nil, err
	}
	decoder := json.NewDecoder(bytes.NewReader(data))
	decoder.UseNumber()
	value, err := electraValue(decoder, 0)
	if err != nil {
		return nil, err
	}
	result, ok := value.(object)
	if !ok {
		return nil, fmt.Errorf("Electra preset must be a JSON object")
	}
	if _, err := decoder.Token(); err != io.EOF {
		return nil, fmt.Errorf("unexpected content after Electra preset")
	}
	return result, nil
}

func electraValue(decoder *json.Decoder, depth int) (any, error) {
	if depth > 32 {
		return nil, fmt.Errorf("Electra JSON nesting budget exceeded")
	}
	token, err := decoder.Token()
	if err != nil {
		return nil, err
	}
	switch token {
	case json.Delim('{'):
		result := object{}
		for decoder.More() {
			keyToken, err := decoder.Token()
			if err != nil {
				return nil, err
			}
			key := keyToken.(string)
			if _, present := result[key]; present {
				return nil, fmt.Errorf("duplicate Electra JSON field %q", key)
			}
			value, err := electraValue(decoder, depth+1)
			if err != nil {
				return nil, err
			}
			switch strings.ToLower(key) {
			case "lua", "script", "scripts", "function", "formatter":
				if value != nil && value != "" {
					return nil, fmt.Errorf("unsupported Electra script field %q", key)
				}
			case "type":
				if value == "lua" || value == "function" {
					return nil, fmt.Errorf("unsupported Electra script action")
				}
			}
			result[key] = value
		}
		_, err = decoder.Token()
		return result, err
	case json.Delim('['):
		var result []any
		for decoder.More() {
			value, err := electraValue(decoder, depth+1)
			if err != nil {
				return nil, err
			}
			result = append(result, value)
		}
		_, err = decoder.Token()
		return result, err
	default:
		return token, nil
	}
}
