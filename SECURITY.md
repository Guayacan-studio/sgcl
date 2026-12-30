# Security policy

Report a vulnerability privately through
[GitHub's private vulnerability reporting](https://github.com/Guayacan-studio/sgcl/security/advisories/new), not in a
public issue or pull request.

Useful in a report: the SGCL commit, the platform and C++ toolchain, the smallest program that shows the problem, and
what an attacker gains from it.

In scope: the headers in `sgcl/`, used as [SPEC.md](SPEC.md) allows, and the CI of this repository. What SPEC.md calls
undefined behaviour is a bug of the program that does it. Fixes go into `main`.
