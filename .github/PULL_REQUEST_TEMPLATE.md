<!--
What the series does as a whole, and why; for a specification, which one
and which version. A series that is not ready to merge is opened as a
draft. The rules are in docs/CONTRIBUTING.md.
-->

## What it does

## How it was tested

<!--
The platform and configuration, the toolchain, and the QEMU command line
or the hardware it ran on.
-->

## Checklist

- [ ] One logical change per commit, and each body says what was wrong
      and why the change does what it does
- [ ] Every commit builds with `make W=1` and passes
      `sh scripts/boot-test.sh build`
- [ ] Every commit passes `scripts/checkpatch.sh <base>..`
- [ ] Every commit is signed off (`git commit -s`), and a fix names the
      commit it fixes (`Fixes:`)
- [ ] What it implements is ratified, and the description names the
      specification and its version
- [ ] A new path that takes something from S-mode says what it trusts
      and checks the rest
- [ ] The documentation says what changed
