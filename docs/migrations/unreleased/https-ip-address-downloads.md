---
breaking = false
summary = "Model downloads from an https IP address check the certificate chain"
---

## Behavior changes
- `pulp::runtime::download_file` now checks the certificate chain for an
  `https://<ip-address>/` URL as it does for a host name. A self-signed or
  otherwise untrusted certificate used to be accepted there and is now refused.
  Host-name URLs are unchanged.
- Code that uses the bundled `httplib.h` directly gets the same check, drops
  cookies on a redirect to another origin, and refuses a request target that
  contains line breaks and other control characters except tab.

## Migration steps
- Serve downloads from a host name, or use a certificate that a trusted
  authority issued for the IP address.
