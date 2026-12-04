# Indexed chain metadata in the node CLI

`--indexed-chain-metadata` opens an existing activated schema-v3 store with the experimental authenticated metadata index. It is an explicit startup option. An ordinary open keeps the existing metadata representation, including after an indexed process has accepted more blocks. The option changes no consensus rule, network identity, RPC operation identifier, or durable schema.

Stop the node before changing startup options. Activate branch storage separately with `enable-branch-state` after reviewing the [branch-state documentation](../persistent-branch-state.md). Indexed startup refuses missing or unactivated stores; it cannot initialize or migrate one.

```sh
cupidcoin --network testnet-v1 --datadir DIRECTORY --indexed-chain-metadata info
cupidcoin --network testnet-v1 --datadir DIRECTORY --indexed-chain-metadata --disk-selected-state verify
cupidcoin --network testnet-v1 --datadir DIRECTORY --indexed-chain-metadata --disk-selected-state \
  --restart-anchor BLOCKS:DIGEST run --listen 127.0.0.1:PORT --local-rpc
```

The flag takes no value and cannot repeat. It supports `run`, `serve`, `sync`, `info`, `verify`, `mine`, `balance`, `export-block`, `import-block`, `restart-anchor`, and `collect-branch-garbage`. Unsupported commands reject the option before opening node storage. `run --local-rpc` exposes the same local RPC protocol from the indexed process; RPC client commands use their ordinary syntax. Reindexing and activation use their separate commands without the indexed option.

The [disk-selected option](disk-selected-state.md) independently removes the resident selected UTXO map and transaction-ID set. Both options can be combined with a local restart anchor retained from independently validated local history. The anchor is not a peer checkpoint. A mismatch fails, and an older anchor cannot detect loss of its unanchored suffix. Garbage collection requires full validation and therefore does not accept `--restart-anchor`.

The normal JSON information record includes the additive boolean `indexed_chain_metadata`, which reports the representation used by that process. It is `false` on ordinary opens and `true` with the new option, including the final record from a stopped `run` process. Other chain counts and values keep their existing meaning.

The index is a private temporary workspace. Content-addressed nodes are authenticated by the trusted roots held in each Chain snapshot. Canonical replay or a locally retained restart anchor establishes its contents on each open. This option does not remove all history-dependent allocations or implement pruning. Full verification still constructs the independent reference replay, and the metadata backend's documented bounds and remaining limitations apply.

The CLI regression exercises ordinary and indexed reopen, combined startup options, mining, balance queries, block export and import, collection, actual peer serving and synchronization, and a continuous indexed node with local RPC. It also checks rejected options and unactivated stores for changes to files and directory permissions. The tests use disposable private-test chains and preserve the existing timeout limits.
