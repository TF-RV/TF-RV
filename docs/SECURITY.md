# Security policy

How a vulnerability in the firmware is reported, and what happens to the
report.

## Reporting a vulnerability

A suspected vulnerability is reported in private, never in an issue, a
pull request or a comment:

* on GitHub, with "Report a vulnerability" in the repository's
  [security advisories][report];
* or by email to a maintainer listed in [MAINTAINERS][maintainers].

A report needs no name: an email from any address will do.

It holds what is needed to reproduce the flaw: the commit, the platform
and its configuration, the toolchain, the next stage and its device tree,
and the steps, as a QEMU command line where QEMU can show it. And it says
what software, at which privilege level and in which domain, gets what it
should not.

## What is a vulnerability

A way for less trusted software to reach what
[threat-model.md](threat-model.md) says is protected: the firmware itself,
another domain, the machine as a whole, or the policy S-mode sets for
U-mode, or a hypervisor for its guests, where the firmware is in between.
What the threat model lists under [Not protected](threat-model.md#not-protected)
are limits of the design, not vulnerabilities; a way around a protection it
claims is one. A build whose boot log has an `INSECURE:` line gives up what
that line says.

## What happens to a report

* It is acknowledged within a week and assessed with the reporter.
* The fix is written and reviewed in private, in the temporary private
  fork of the draft advisory.
* The vulnerability is disclosed when the fix is merged, and at the latest
  90 days after the report, unless the reporter and the maintainers agree
  on another date.
* It is published as a GitHub security advisory with a CVE ID, and the
  reporter is credited unless they ask not to be.

## Notice before disclosure

There is no list of parties told of a vulnerability before it is
disclosed. Until there is one, nobody learns of an unfixed vulnerability
but the reporter and those the maintainers need for the fix.

## Supported versions

Only the latest release is supported. A fix goes to `main` and into the
next release; earlier releases are not updated.

[report]: https://github.com/TF-RV/TF-RV/security/advisories/new
[maintainers]: https://github.com/TF-RV/TF-RV/blob/main/MAINTAINERS
