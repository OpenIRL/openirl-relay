# Security policy

## Supported versions

Security fixes go into the latest release. Older releases are not patched.

## Reporting a vulnerability

Do not open a public issue, discussion or pull request for a vulnerability.

Report it privately through GitHub: open the repository's **Security** tab and
choose **Report a vulnerability**. Only the maintainers can see the report.

Include:

- the affected version or commit,
- the component (ingest, egress, management API, public stats, plugin host,
  installer),
- steps to reproduce, or a proof of concept,
- the impact as you understand it.

You will get an acknowledgement, and we will keep you updated while we work on
a fix. We will credit you in the release notes unless you ask us not to.

## Scope

In scope:

- the relay binary and its listeners,
- the management API and the public stats endpoint,
- the plugin host,
- `relay.sh` and the production compose file.

Out of scope:

- vulnerabilities in libsrt that also affect the upstream Haivision release
  (report those upstream),
- deployments that expose the management listener (port 8081) to the
  internet, which the documentation says not to do.
