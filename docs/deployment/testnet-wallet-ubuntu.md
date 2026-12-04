# Install the testnet wallet on Ubuntu

The desktop preview targets Ubuntu 24.04 on amd64 and arm64. It includes the Qt wallet, matching command-line node and offline `/usr/bin/cupidcoin-history` utility. Use the package with a graphical session. WSL users can open the wallet from a WSLg terminal. Wallet and node data belong on a private Linux filesystem.

## Download and install

Download the `.deb` for the architecture reported by `dpkg --print-architecture` and its `SHA256SUMS` file. Set `PACKAGE` to the downloaded filename and `REVISION` to the full source commit in the release notes. [CupidCoin releases](https://github.com/cupidthecat/cupidcoin/releases)

```sh
awk -v package="$PACKAGE" '$2 == package { print }' SHA256SUMS | sha256sum --check -
gh attestation verify "$PACKAGE" --repo cupidthecat/cupidcoin \
  --signer-workflow cupidthecat/cupidcoin/.github/workflows/testnet-wallet-packages.yml \
  --source-ref refs/heads/main --source-digest "$REVISION" --deny-self-hosted-runners
sudo apt install "./$PACKAGE"
```

Ubuntu supplies Qt and its platform plugins through the package dependencies.

## Connect the wallet

Run the node and wallet as the same Linux account. In one terminal, create a private directory and start the packaged node. Run `rpc-info` from a second terminal to check whether the node is ready.

```sh
install -d -m 700 "$HOME/cupidcoin-testnet-v1"
/usr/bin/cupidcoin --network testnet-v1 --datadir "$HOME/cupidcoin-testnet-v1" \
  run --connect 45.56.117.237:39454 --local-rpc

# In a second terminal
/usr/bin/cupidcoin --network testnet-v1 --datadir "$HOME/cupidcoin-testnet-v1" rpc-info
```

Open **CupidCoin Testnet Wallet** from the application menu, or run `/usr/bin/cupidcoin-qt --network testnet-v1`. In the wallet, choose the node directory created above and select **RPC**. The window shows the selected network. Create or open a separate encrypted vault under your Linux home directory. Testnet-v1 coins have no monetary value. [Wallet guide](https://github.com/cupidthecat/cupidcoin/blob/main/docs/qt-wallet.md)

When upgrading, close the wallet and stop the node before installing the newer package. Restart both programs after installation. Keep the vault, encrypted backups and local node directory if you remove the package.

## Build and verify a candidate

On Ubuntu 24.04, install the build prerequisites, including `qt6-base-dev` and `dpkg-dev`. The rebuild command builds the pinned OpenSSL and SQLite sources, all three executables and the package in two directories. It publishes the candidate to the output directory after both builds agree byte for byte.

```sh
python3 contrib/check-node-rebuild.py --rebuild-dependencies --wallet-package-dir build/wallet-package
```

The hosted workflow uses native amd64 and arm64 runners. Each package is installed through APT in a separate Ubuntu job. Qualification checks the installed files and per-binary runtime, all three genesis identities, a disposable regtest history export, commitment verification and restoration followed by full node verification. It also compares disk and resident archive verification, checks scratch cleanup and recovers a block against bytes exported by the installed node. The installation job checks the testnet transaction-status RPC and a visible testnet Qt window under Xvfb using the desktop launcher. These checks cover the X11 launch path. The package recommends Ubuntu's Qt Wayland plugin for Wayland sessions. Default-branch attestations follow both installation checks. [Ubuntu wallet package workflow](https://github.com/cupidthecat/cupidcoin/actions/workflows/testnet-wallet-packages.yml)

The package records its binary digests, ELF dependencies, symbol requirements and Qt source version in `/usr/share/doc/cupidcoin-testnet-wallet/BUILD-INFO.json`. Dependencies on system libraries come from `dpkg-shlibdeps`. The package uses a timestamp from the source commit and root-owned archive entries. Ubuntu supplies the Qt shared libraries through APT. The license texts and the Qt source notice are included in the package. [Debian package tool documentation](https://manpages.debian.org/unstable/dpkg/dpkg-deb.1.en.html) · [Qt Linux deployment documentation](https://doc.qt.io/qt-6/linux-deployment.html)

The current verifier requires layout 2 (`package_layout: 2`), including
all three executables. For older two-binary wallet releases, pass
`--layout 1` explicitly to `contrib/wallet_package.py` with the original
revision and source date epoch. That layout has no layout field and cannot
qualify history restoration. The default verifier does not accept a missing
history utility as a legacy package. With `--installed-root`, use
`--require-disk-history` to require disk replay, location and recovery checks.
Older layout 2 packages can still be checked without this flag. To use the
utility, close the node and follow the [offline archive instructions](testnet-v1-linux.md#export-and-restore-chain-history).
