// SPDX-License-Identifier: MIT
package main

type provenance struct {
	Kind            string `json:"kind"`
	Origin          string `json:"origin"`
	License         string `json:"license"`
	ImporterVersion string `json:"importerVersion"`
}

type parameterDomain struct {
	Kind    string `json:"kind"`
	Minimum int    `json:"min"`
	Maximum int    `json:"max"`
	Step    int    `json:"step"`
}

type parameterSend struct {
	Kind    string `json:"kind"`
	Number  int    `json:"number"`
	Channel int    `json:"channel,omitempty"`
}

type parameter struct {
	ID     string          `json:"id"`
	Domain parameterDomain `json:"domain"`
	Send   parameterSend   `json:"send"`
}

type devicePackage struct {
	SchemaVersion  int             `json:"schemaVersion"`
	Revision       string          `json:"revision"`
	ID             string          `json:"id"`
	PackageVersion string          `json:"packageVersion"`
	MinimumSDK     string          `json:"minSdk"`
	Model          model           `json:"model"`
	Identity       packageIdentity `json:"identity"`
	Parameters     []parameter     `json:"parameters"`
	Operations     []operation     `json:"operations"`
	Source         provenance      `json:"source"`
}

type packageIdentity struct {
	Mode     string `json:"mode"`
	Evidence string `json:"evidence"`
}

type operation struct {
	ID           string `json:"id"`
	Effect       string `json:"effect"`
	MaxFrames    int    `json:"maxFrames"`
	MaxBytes     int    `json:"maxBytes"`
	DeadlineMS   int    `json:"deadlineMs"`
	MinimumGapMS int    `json:"minimumGapMs"`
}

func newPackage(o importOptions, d definition) devicePackage {
	parameters := make([]parameter, 0, len(d.Mappings))
	for _, m := range d.Mappings {
		parameters = append(parameters, parameter{
			ID:     m.ID,
			Domain: parameterDomain{Kind: "integer", Minimum: m.Min, Maximum: m.Max, Step: 1},
			Send:   parameterSend{Kind: m.Kind, Number: m.Number, Channel: m.Channel},
		})
	}
	origin := o.origin
	if origin == "" {
		origin = "urn:sha256:" + o.pin
	}
	return devicePackage{
		SchemaVersion:  1,
		Revision:       o.pin,
		ID:             o.id,
		PackageVersion: "1.0.0",
		MinimumSDK:     "1.252.0",
		Model:          d.Model,
		Identity:       packageIdentity{Mode: "manual", Evidence: "local source metadata"},
		Parameters:     parameters,
		Operations:     []operation{},
		Source:         provenance{Kind: o.format, Origin: origin, License: o.license, ImporterVersion: importerVersion},
	}
}

type importReceipt struct {
	Format               string    `json:"format"`
	ImporterVersion      string    `json:"importerVersion"`
	SourceSHA256         string    `json:"sourceSha256"`
	PackageSHA256        string    `json:"packageSha256"`
	PackageID            string    `json:"packageId"`
	Model                model     `json:"model"`
	Origin               string    `json:"origin,omitempty"`
	License              string    `json:"license"`
	Attribution          string    `json:"attribution,omitempty"`
	LocalImport          bool      `json:"localImport"`
	DistributionEligible bool      `json:"distributionEligible"`
	Mappings             []mapping `json:"mappings"`
	ExternalOnly         []string  `json:"externalOnly"`
}

func newReceipt(o importOptions, d definition, packageDigest string) importReceipt {
	return importReceipt{
		Format:          o.format,
		ImporterVersion: importerVersion,
		SourceSHA256:    o.pin,
		PackageSHA256:   packageDigest,
		PackageID:       o.id,
		Model:           d.Model,
		Origin:          o.origin,
		License:         o.license,
		Attribution:     o.attribution,
		LocalImport:     true,
		// A claimed license cannot authorize publication of a derivative.
		DistributionEligible: false,
		Mappings:             d.Mappings,
		ExternalOnly:         append([]string{}, d.External...),
	}
}
