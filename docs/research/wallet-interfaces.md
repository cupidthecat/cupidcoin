# Wallet interfaces and local node access

The current C++ backend can construct a signed transaction from several derived owners without teaching the CLI how to sign an individual input. Public balance, history and fee queries also have separate C++ entry points. A native application should call these same operations instead of implementing a second wallet format, derivation profile or signing transcript.

## Native toolkit

[Qt Widgets](https://doc.qt.io/qt-6/qtwidgets-index.html) provides native desktop widgets, model/view controls and accessibility support. [Qt's licensing documentation](https://www.qt.io/licensing/open-source-lgpl-obligations) describes obligations when distributing its open-source LGPL components. [wxWidgets](https://www.wxwidgets.org/about/licence/) is another C++ toolkit using native controls and a library licence exception designed to permit binary distribution. The optional [Qt wallet](../qt-wallet.md) implements the first receiving and payment-review window against the local C++ backend. Keyboard and assistive-technology audits on supported platforms remain future work.

## Authenticated local RPC

[Bitcoin Core's JSON-RPC security guidance](https://github.com/bitcoin/bitcoin/blob/master/doc/JSON-RPC-interface.md) discusses cookie authentication and the risks of exposing a powerful RPC interface to untrusted clients. For CupidCoin, start with an owner-only local Unix-domain socket, verify peer credentials using the Linux [unix(7)](https://man7.org/linux/man-pages/man7/unix.7.html) interface, and keep wallet unlock and signing authority separate from public queries. A cookie, if used, must be private and must not be accepted over the peer transport. A process with the wallet owner's privileges remains a threat; file permissions and peer credentials are not process isolation. Design bounded requests, cancellation, response sizes and separate capability checks before adding methods. RPC operations must pass through the node's existing serialized owner loop, not use Node concurrently or hold a database snapshot across a socket wait.

Keep secret material out of command arguments, logs, public RPC and view models. A payment confirmation must present recipient, exact amount, fee, change and the identity of the reviewed transaction before authorization. Recovery and issuance errors after publication must preserve the existing distinction between failed operations and uncertain durability. Independent node validation remains mandatory after signing. The equivalent Windows named-pipe and macOS local-socket permission and credential rules require platform tests before support is claimed.

The implemented [local RPC service](local-rpc.md) supports the optional graphical wallet alongside its explicit direct and offline workflows. It uses authenticated same-UID Unix connections, and the GUI signs locally. The original security guidance above remains relevant; public deployment and all mainnet decisions remain outside this work.
