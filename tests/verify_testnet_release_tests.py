# Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
"""Exercise the release receipt without a network or GitHub credentials."""
import contextlib
import hashlib
import io
import json
from pathlib import Path
import runpy
import subprocess
import tempfile
import unittest
from unittest import mock


VERIFIER = runpy.run_path(str(Path(__file__).resolve().parents[1] / "contrib/verify-testnet-release.py"))
REVISION = "0123456789abcdef0123456789abcdef01234567"
SHORT = REVISION[:12]


def subject(name, checksum):
    return {"name": name, "digest": {"sha256": checksum}}


def response(subjects):
    return [{"verificationResult": {"statement": {"subject": subjects}}}]


class ReleaseTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        root = Path(temporary.name)
        self.node = root / "node"
        self.wallet = root / "wallet"
        self.paths = [
            self.node / f"linux-{machine}" / f"cupidcoin-testnet-v1-linux-{machine}-{SHORT}.tar.gz"
            for machine in ("x86_64", "aarch64")
        ] + [
            self.wallet / f"wallet-{arch}" / f"cupidcoin-testnet-wallet_0.1.0~testnet.1+git{SHORT}_{arch}.deb"
            for arch in ("amd64", "arm64")
        ]
        self.checksums = []
        for index, path in enumerate(self.paths):
            path.parent.mkdir(parents=True)
            self.checksums.append(self.write_package(path, f"package {index}".encode()))
        self.families = [response([subject(path.name, checksum) for path, checksum in zip(
            self.paths[start:start + 2], self.checksums[start:start + 2])]) for start in (0, 2)]

    @staticmethod
    def write_package(path, data):
        path.write_bytes(data)
        checksum = hashlib.sha256(data).hexdigest()
        prefix = "./" if path.suffix == ".deb" else ""
        (path.parent / "SHA256SUMS").write_text(f"{checksum}  {prefix}{path.name}\n", encoding="ascii")
        return checksum

    def gh(self, command, **kwargs):
        path = Path(command[3])
        checksum = hashlib.sha256(path.read_bytes()).hexdigest()
        index = self.checksums.index(checksum)
        workflow = VERIFIER["NODE_WORKFLOW"] if index < 2 else VERIFIER["WALLET_WORKFLOW"]
        self.assertEqual(command, ["gh", "attestation", "verify", str(path.resolve()),
            "--repo", VERIFIER["REPO"], "--signer-workflow", f"{VERIFIER['REPO']}/.github/workflows/{workflow}",
            "--source-ref", "refs/heads/main", "--source-digest", REVISION,
            "--deny-self-hosted-runners", "--format", "json"])
        return subprocess.CompletedProcess(command, 0, json.dumps(self.families[index // 2]), "")

    def run_verifier(self, side_effect=None):
        stdout, stderr = io.StringIO(), io.StringIO()
        with mock.patch.object(subprocess, "run", side_effect=side_effect or self.gh) as gh:
            with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
                code = VERIFIER["main"](["--revision", REVISION, "--node-dir", str(self.node),
                                         "--wallet-dir", str(self.wallet)])
        return code, stdout.getvalue(), stderr.getvalue(), gh.call_count

    def test_complete_release(self):
        code, stdout, stderr, calls = self.run_verifier()
        self.assertEqual((code, stderr, calls), (0, "", 4))
        receipt = json.loads(stdout)
        self.assertEqual(receipt["source_revision"], REVISION)
        self.assertEqual(receipt["source_ref"], "refs/heads/main")
        self.assertTrue(receipt["deny_self_hosted_runners"])
        self.assertEqual([(item["file"], item["sha256"]) for item in receipt["subjects"]],
                         list(zip([path.name for path in self.paths], self.checksums)))

    def test_substitute_other_architecture(self):
        for first in (0, 2):
            with self.subTest(family=first):
                original = self.paths[first + 1].read_bytes()
                self.write_package(self.paths[first + 1], self.paths[first].read_bytes())
                code, stdout, stderr, calls = self.run_verifier()
                self.assertEqual((code, stdout, calls), (1, "", 0))
                self.assertIn("four distinct", stderr)
                self.write_package(self.paths[first + 1], original)

    def test_swap_architectures(self):
        for first in (0, 2):
            with self.subTest(family=first):
                a, b = self.paths[first:first + 2]
                original_a, original_b = a.read_bytes(), b.read_bytes()
                self.write_package(a, original_b)
                self.write_package(b, original_a)
                code, stdout, stderr, _ = self.run_verifier()
                self.assertEqual((code, stdout), (1, ""))
                self.assertIn("no verified subject binds", stderr)
                self.write_package(a, original_a)
                self.write_package(b, original_b)

    def test_malformed_or_empty_results(self):
        malformed = ["", "not json", "[]", "{}", "[null]", "[{}]",
                     json.dumps(response([])), json.dumps(response([None])),
                     json.dumps(response([{"name": self.paths[0].name, "digest": {}}])),
                     json.dumps(response([subject(self.paths[0].name, "invalid")]))]
        for output in malformed:
            with self.subTest(output=output):
                code, stdout, stderr, calls = self.run_verifier(
                    lambda command, **kwargs: subprocess.CompletedProcess(command, 0, output, ""))
                self.assertEqual((code, stdout, calls), (1, "", 1))
                self.assertTrue(stderr)

    def test_subject_mismatch(self):
        name, checksum = self.paths[0].name, self.checksums[0]
        other_name, other_checksum = self.paths[1].name, self.checksums[1]
        for subjects in ([subject(other_name, checksum)], [subject(name, other_checksum)],
                         [subject(name, other_checksum), subject(other_name, checksum)],
                         [subject(f"./{name}", checksum)]):
            with self.subTest(subjects=subjects):
                code, stdout, stderr, calls = self.run_verifier(lambda command, **kwargs:
                    subprocess.CompletedProcess(command, 0, json.dumps(response(subjects)), ""))
                self.assertEqual((code, stdout, calls), (1, "", 1))
                self.assertIn("no verified subject binds", stderr)

    def test_unverified_statement_is_not_enough(self):
        forged = [{"attestation": {"statement": {"subject": [subject(self.paths[0].name, self.checksums[0])]}}}]
        code, stdout, stderr, calls = self.run_verifier(lambda command, **kwargs:
            subprocess.CompletedProcess(command, 0, json.dumps(forged), ""))
        self.assertEqual((code, stdout, calls), (1, "", 1))
        self.assertIn("invalid verified attestation statement", stderr)

    def test_failed_gh_or_manifest(self):
        code, stdout, stderr, calls = self.run_verifier(lambda command, **kwargs:
            subprocess.CompletedProcess(command, 1, json.dumps(self.families[0]), "verification failed"))
        self.assertEqual((code, stdout, calls), (1, "", 1))
        self.assertIn("attestation rejected", stderr)
        self.paths[0].write_bytes(b"changed after manifest")
        code, stdout, stderr, calls = self.run_verifier()
        self.assertEqual((code, stdout, calls), (1, "", 0))
        self.assertIn("checksum does not match manifest", stderr)


if __name__ == "__main__":
    unittest.main()
