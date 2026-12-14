# Offline device-package SDK

The optional `Pulp::device` target reads a local, data-only device package. It does not open MIDI ports, contact a device, run an interpreter, or perform network I/O. Packages use schema major `1` and a closed vocabulary for model identity, numeric or enum parameter domains, CC7/CC14/RPN/NRPN mappings, bounded read-only or volatile operations, and source provenance.

```cpp
#include <pulp/device/package.hpp>

const auto package = pulp::device::load_package("package.json");
if (!package) return 1;
for (const auto& parameter : package.value().parameters)
    std::cout << parameter.id << " " << pulp::device::to_string(parameter.send.kind) << '\n';
```

An installed SDK exports `Pulp::device` and installs `share/pulp/device/pulp-device-package.schema.json`. The converter contract is deterministic JSON in this schema, with all source rights and importer identity recorded in `source`. Unknown fields, duplicate identifiers, unsupported mappings, invalid ranges, path traversal, executable declarations, and oversized documents are rejected.

JSON objects and arrays may nest up to 32 levels, counting the root object as
level one. The parser reports `budget_exceeded` at `/` for deeper documents
and `invalid_json` at `/` for raw NUL bytes or overlong UTF-8 encodings.
Integer domains use MIDI wire values from 0 through 127 for CC7 and from 0
through 16383 for CC14, RPN, and NRPN.

`load_package` reads regular files relative to the current working directory.
It rejects absolute paths, `..` path components, and symbolic links it finds
while checking the path before opening the file.
