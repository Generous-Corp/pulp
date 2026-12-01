// SPDX-License-Identifier: MIT
package main

import (
	"crypto/sha256"
	"fmt"
	"io"
	"os"
	"strings"
	"unicode"
	"unicode/utf8"
)

const (
	maxInput    = 256 * 1024
	maxMappings = 256
	maxLabel    = 96
)

type model struct {
	Manufacturer string `json:"manufacturer"`
	Name         string `json:"name"`
}

type mapping struct {
	ID      string `json:"id"`
	Label   string `json:"label"`
	Kind    string `json:"kind"`
	Number  int    `json:"number"`
	LSB     *int   `json:"lsb,omitempty"`
	Channel int    `json:"channel,omitempty"`
	Min     int    `json:"min"`
	Max     int    `json:"max"`
	Default *int   `json:"default,omitempty"`
	Bits    int    `json:"bits,omitempty"`
}

type definition struct {
	Model    model
	Mappings []mapping
	External []string
}

func readInput(path string) ([]byte, error) {
	// Only open caller-selected local regular files. Embedded paths are never resolved.
	info, err := os.Stat(path)
	if err != nil {
		return nil, err
	}
	if !info.Mode().IsRegular() || info.Size() > maxInput {
		return nil, fmt.Errorf("expected a regular input file of at most %d bytes", maxInput)
	}
	file, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer file.Close()
	data, err := io.ReadAll(io.LimitReader(file, maxInput+1))
	if err != nil {
		return nil, err
	}
	return data, validateInput(data)
}

func validateInput(data []byte) error {
	if len(data) == 0 || len(data) > maxInput || !utf8.Valid(data) {
		return fmt.Errorf("expected 1–%d bytes of UTF-8", maxInput)
	}
	return nil
}

func digest(data []byte) string {
	return fmt.Sprintf("%x", sha256.Sum256(data))
}

func label(value string) bool {
	return value != "" && len(value) <= maxLabel && strings.TrimSpace(value) == value &&
		strings.IndexFunc(value, unicode.IsControl) == -1 && !strings.ContainsRune(value, unicode.ReplacementChar)
}

func (d *definition) add(m mapping) error {
	if len(d.Mappings) == maxMappings {
		return fmt.Errorf("mapping budget exceeded")
	}
	for _, prior := range d.Mappings {
		if prior.ID == m.ID {
			return fmt.Errorf("duplicate mapping ID %q", m.ID)
		}
		overlap := prior.Channel == m.Channel
		if overlap && (prior.Kind == "nrpn" && m.Kind == "nrpn" && prior.Number == m.Number ||
			isCC(prior.Kind) && isCC(m.Kind) && (prior.Number == m.Number ||
				prior.LSB != nil && *prior.LSB == m.Number || m.LSB != nil && *m.LSB == prior.Number ||
				prior.LSB != nil && m.LSB != nil && *prior.LSB == *m.LSB)) {
			return fmt.Errorf("ambiguous %s address %d for %q and %q", m.Kind, m.Number, prior.ID, m.ID)
		}
	}
	d.Mappings = append(d.Mappings, m)
	return nil
}

func isCC(kind string) bool { return kind == "cc7" || kind == "cc14" }

func (m mapping) validateRange(limit int) error {
	if m.Min < 0 || m.Max < m.Min || m.Max > limit {
		return fmt.Errorf("invalid wire range %d–%d for %s", m.Min, m.Max, m.Kind)
	}
	if m.Default != nil && (*m.Default < m.Min || *m.Default > m.Max) {
		return fmt.Errorf("default %d outside wire range %d–%d", *m.Default, m.Min, m.Max)
	}
	return nil
}
