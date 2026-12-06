# Security policy

## Supported versions

Security fixes go into the latest release. Older releases are not patched.
Check that the issue still exists in the latest release before you report it.

## Reporting a vulnerability

Do not open a public issue, discussion or pull request for a vulnerability.

Report it privately through GitHub: open the repository's **Security** tab and
choose **Report a vulnerability**. Only the maintainers can see the report.

Include:

- the affected version or commit,
- the component (ingest, egress, management API, public stats, plugin host,
  installer),
- steps to reproduce, or a proof of concept,
- the impact as you understand it,
- the relevant configuration, such as `relay.toml` and how the relay is
  deployed (ports, reverse proxy, network layout), with all secrets removed,
- a suggested fix, if you have one.

Do not include real stream keys, API keys or license credentials in the
report.

## What happens next

You will get an acknowledgement, and we will keep you updated while we work on
a fix. Once the fix is released, we publish a security advisory and credit you
in the release notes unless you ask us not to. Please do not disclose the issue
publicly before then.

## Scope

In scope:

- the relay binary and its listeners,
- the management API and the public stats endpoint,
- the plugin host,
- `relay.sh` and the production compose file.

Out of scope:

- vulnerabilities in libsrt that also affect the upstream Haivision release
  (report those upstream),
- vulnerabilities in OpenIRL Console, the management UI (report those to
  [its repository](https://github.com/OpenIRL/openirl-console/security)),
- deployments that expose the management listener (port 8081) to the
  internet, which the documentation says not to do.
