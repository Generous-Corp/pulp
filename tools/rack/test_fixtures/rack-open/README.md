These fixtures pin the on-disk format written by VCV Rack 2 when it saves a
patch: a Zstandard-compressed tar with a root `patch.json` member.

`rack-saved-valid.vcv` contains `source/valid/patch.json`,
`rack-saved-malformed.vcv` contains `source/malformed/patch.json`, and
`rack-saved-missing.vcv` contains only `source/missing/readme.txt`. They were
created on macOS through `/usr/bin/tar` with a local zstd encoder available:

```sh
COPYFILE_DISABLE=1 /usr/bin/tar --no-xattrs --zstd \
  -cf rack-saved-valid.vcv -C source/valid patch.json
```

The malformed and missing variants use the same command with their respective
source directory and member. Keeping the tiny sources beside the binary files
makes the archive fixtures reproducible and reviewable.

`rack-saved-rack2-valid.vcv` matches Rack 2.6.6's exact member layout: a
zero-byte `./` directory marker followed by regular `./patch.json`. The simpler
root-member fixture remains as compatibility coverage.

The wavetable test in `test_generate_safety.py` builds a small USTAR inside
a raw Zstandard frame in memory. It matches the directory layout of Rack 2's
factory template and includes a synthetic PCM table. The decoder can skip
one regular `modules/<numeric id>/wavetable.wav` per declared module directory
after checking the RIFF/WAVE envelope and byte count. It returns only
`patch.json`. It never extracts or plays the table. The patch identity still
covers every original byte, including the table. Other module assets remain
unsupported.

The layout was checked against Rack 2.6.6 Pro's bundled `template.vcv`
(SHA-256 `8bf78064adccf8d969320191bac43cb2b206e1807cad86036362819d83394de6`).
Its archive directory lists these members in order. The stock patch and its
audio are not distributed here.

| Member | Bytes |
| --- | ---: |
| `./` | 0 |
| `./modules/` | 0 |
| `./patch.json` | 13646 |
| `./modules/1878679374588749/` | 0 |
| `./modules/1878679374588749/wavetable.wav` | 2092 |

The `traversal`, `absolute`, `symlink`, `hardlink`, `nonregular`, `oversized`,
`duplicate`, `checksum`, `trailing`, `root-directory-payload`,
`nested-directory`, `extra-root-regular`, and `extra-nested-regular` variants
are adversarial tar archives.
They prove the decoder rejects unsafe paths, non-regular members, expansion
beyond the declared limit, duplicate root `patch.json` members, invalid header
checksums, extra regular payloads, and trailing ambiguity without extracting
anything. They were assembled as exact tar fixtures with Python's `tarfile`
writer or macOS `/usr/bin/tar`, then compressed with zstd v1.5.7; their exact
rejection reasons are asserted by `test_generate_safety.py`.
