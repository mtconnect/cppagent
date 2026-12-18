# Security Policy

## Steward and Security Contact

The MTConnect C++ Agent is stewarded by **AMT — The Association For
Manufacturing Technology**. Security vulnerabilities are handled through
GitHub's private advisory process described below. The security contact
for the project is **Will Sobel (wsobel@amtonline.org)**.

## Supported Versions

The agent's `major.minor.patch` version tracks the version of the
MTConnect standard it implements. Build and release-candidate (RC) numbers
are incremented and published on a regular cadence; the most recent of
these is the latest release.

Fixes — security fixes included — are made on the **latest release** and
are **not back-ported** to earlier versions. Releases remain
backward-compatible with earlier versions, so upgrading to the latest
release is the supported way to receive security fixes. Security and
vulnerability issues are addressed promptly on the current release line
rather than held for the regular release cadence.

| Version        | Supported                               |
| -------------- | --------------------------------------- |
| Latest release | Yes                                     |
| Older releases | No — upgrade to the latest release      |

If you run a 1.x version, upgrade to the current release to receive fixes.

## Reporting a Vulnerability

Please do not report security vulnerabilities in public issues, pull requests or discussions.

Report them privately through GitHub instead:

1. Go to the [Security tab](https://github.com/mtconnect/cppagent/security) of this repository.
2. Select **Report a vulnerability**.
3. Fill in the form.

Please include:

- The agent version, and whether you built it yourself or used a published binary or Docker image.
- The relevant parts of your `agent.cfg`, such as `BrowserView`, `AllowPut`, the sinks and the sources.
- Steps to reproduce the problem, with a request, adapter data or file that shows it if you have one.
- What an attacker can do with it, and what they need first (for example network access to the agent, `AllowPut`, or control of an adapter).
- Any mitigation you have found.

## What to Expect

We aim to acknowledge your report within **3 business days** and to give
an initial assessment within about **7 days**. We will keep you updated
through the advisory on GitHub.

We practice coordinated disclosure: we publish the fix and the security
advisory together, and we ask that details stay private until then. Our
default disclosure window is up to **90 days** from the report, which we
can extend by mutual agreement if a fix needs more time.

When a fix is ready we will publish a release and a security advisory. We
are glad to credit you in the advisory; tell us if you would rather not be
named.

## Secure Development

The agent is developed, reviewed, built and tested on GitHub.

- All changes are made through pull requests and require code review before they are merged.
- Release artifacts are built on clean, GitHub-hosted Actions runners.
- Dependencies are managed with Conan and are reviewed before they are added or updated.

The repository runs these automated checks:

- **Code scanning (CodeQL):** GitHub's CodeQL analysis runs over the C/C++ agent code as well as the GitHub Actions, JavaScript/TypeScript, Python and Ruby in the repository.
- **Dependency vulnerability scanning (OSV-Scanner):** the committed per-OS `conan.lock` dependency graphs are scanned against the OSV database.
- **Dependabot:** opens pull requests for vulnerable or out-of-date dependencies and GitHub Actions.

Each release additionally publishes a **CycloneDX Software Bill of
Materials (SBOM)** together with **build-provenance and SBOM
attestations** generated on the GitHub Actions runners, and all GitHub
Actions used in CI are **pinned to commit SHAs**.

Planned improvements on our roadmap include secret scanning with push
protection, signed commits, formal branch-protection rulesets, OpenSSF
Scorecard, ASan/UBSan builds in CI, and fuzz testing.

## Regulatory Reporting (Cyber Resilience Act)

> **Draft — pending AMT and legal review.** This section describes how the
> project intends to handle reporting obligations under the EU Cyber
> Resilience Act (CRA). The wording is not final and does not constitute a
> legal determination.

Under the CRA (Regulation (EU) 2024/2847), AMT acts as the **open-source
software steward** (Article 24) for the agent — a role with more limited
obligations than those of a commercial **manufacturer**. The CRA's
incident- and vulnerability-reporting regime (Article 14) sets, for
manufacturers, an **early warning within 24 hours**, a **notification
within 72 hours**, and a **final report within 14 days** for actively
exploited vulnerabilities and severe security incidents, with the relevant
national CSIRT and **ENISA** as the recipients.

AMT intends to support coordinated reporting to ENISA consistent with its
steward obligations and to cooperate with the authorities as required. The
precise obligations, timelines and responsibilities that apply to AMT as a
steward — as distinct from a manufacturer — will be confirmed with AMT and
legal counsel before this section is treated as authoritative.

## Scope

The agent is usually deployed on a plant network and often has no authentication in front of it. Reports are in scope when they affect the agent's own code, for example:

- The REST sink (HTTP and WebSocket), including the browser viewer in `styles/`.
- The MQTT sinks and sources.
- Parsing of adapter (SHDR and MQTT) data, assets, `Devices.xml` and `agent.cfg`.
- The mruby scripting integration.

Problems in a dependency (Boost, libxml2, mruby, and others) should be reported to that project. Let us know as well if the agent needs to update the dependency or work around it.
