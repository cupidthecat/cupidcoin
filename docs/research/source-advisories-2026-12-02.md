# Source advisory review, December 2, 2026

The December 2 OSV batch query used Git commits. For OpenSSL we resolved the annotated release tag to the underlying commit. For SQLite we used the Git mirror of the release. The installed amalgamation comes from SQLite's separately checksummed release archive. The independent ML-DSA test library already uses a commit pin. The source inventory records the archive digests. [Source inventory](../source-sbom.cdx.json) · [OSV query API](https://google.github.io/osv.dev/api/).

| Input | Git commit queried | Advisory IDs returned |
| --- | --- | --- |
| OpenSSL 3.5.10, node dependency | `938b2b47eb2a7c2d12fd0f23aa14b560249883ca` | 0 |
| SQLite 3.54.1, node dependency | `57520227c95396ce39ba6ecaac8d475b78dd3964` | 1, CVE-2026-119586 |
| mldsa-native v2.1.0, tests | `c9999d77599a9f0f0281ad745ad59a83f177b22c` | 0 |
| OpenSSL 3.0.6, historical query control | `75a6bc17f32505421a78476a972d4d9b74f303b6` | 65 |

The control returned known advisories including CVE-2022-3602. It tests the query path for a historical OpenSSL commit. Coverage and update timing can differ between projects. A zero count is a statement about the records returned that day. OpenSSL's release notes identify 3.5.10 as a security update dated December 1. [OpenSSL 3.5 release notes](https://openssl-library.org/news/openssl-3.5-notes/) · [OpenSSL 3.5 advisories](https://openssl-library.org/news/vulnerabilities-3.5/).

## SQLite finding

CVE-2026-119586 concerns the recovery command in the SQLite command-line shell. The pinned builder compiles `sqlite3.c` into a static library. Inspection of the local installation found two headers and `libsqlite3.a`. Running `ar t` on the archive listed one member, `sqlite3.o`. CupidCoin's reindex reads and validates block bodies through the library API. The affected shell component is absent from this build. Reassess the advisory if a release packages the shell or introduces a recovery procedure that uses it. Independently installed tools and packaging choices need their own inventory. [SQLite maintainer assessment](https://www.sqlite.org/cves.html) · [CVE record](https://www.cve.org/CVERecord?id=CVE-2026-119586).

## Repeat the query

This read-only request submits the four public revisions in table order. Check the HTTP status, all four result objects and any continuation tokens before interpreting the response. The historical run returned four complete objects. A later query can return additional or revised advisories.

```sh
curl --fail --silent --show-error --header 'Content-Type: application/json' \
  --data-binary @- https://api.osv.dev/v1/querybatch <<'JSON'
{"queries":[
  {"commit":"938b2b47eb2a7c2d12fd0f23aa14b560249883ca"},
  {"commit":"57520227c95396ce39ba6ecaac8d475b78dd3964"},
  {"commit":"c9999d77599a9f0f0281ad745ad59a83f177b22c"},
  {"commit":"75a6bc17f32505421a78476a972d4d9b74f303b6"}
]}
JSON
```

This scan covers the three source revisions listed above. Toolchains, operating-system packages, release artifacts, hardware behavior and undisclosed defects require other checks.
