# AGENTS.md

Guidance for coding agents working in hogd.

## Review rules

Before you write or review hogd code, read `review.yaml` in
[thruputchain/principles](https://github.com/thruputchain/principles). The Milo
review bot checks hogd PRs against those rules, so code that follows them avoids
review comments.

## x23

Before you change anything under `x23/`, read `x23/AGENTS.md`.

## IPv4-only hosts

Tests must pass in sandboxes without IPv6. Parsing or formatting an IPv6
address never needs it. A test that opens an IPv6 socket skips unless
`x23::test::ipv6_loopback_available()` (`x23/tests/ipv6_loopback.h`).
