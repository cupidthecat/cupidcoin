# Indexed chain metadata in the node CLI

`--indexed-chain-metadata` opens an existing activated schema-v3 store with the experimental authenticated metadata index. It is an explicit startup option. An ordinary open keeps the existing metadata representation, including after an indexed process has accepted more blocks. The option changes no consensus rule, network identity, existing RPC operation identifier, or durable schema.

**Subsequent implementation — issue #151.** Commit `1faee1546e511a0e518fd0f0726521a15dfeac64` adds `rpc-collect-private-indexes [SECONDS]` for a running node with local RPC and either private index enabled. The client uses the node's configured representation; it does not take indexed startup flags. [Private index collection](private-index-collection.md) documents operation 18, report fields and separate qualification. The earlier CLI checks below concern the startup option and durable branch collection.

Stop the node before changing startup options. Activate branch storage separately with `enable-branch-state` after reviewing the [branch-state documentation](../persistent-branch-state.md). Indexed startup refuses missing or unactivated stores; it cannot initialize or migrate one.

```sh
cupidcoin --network testnet-v1 --datadir DIRECTORY --indexed-chain-metadata info
cupidcoin --network testnet-v1 --datadir DIRECTORY --indexed-chain-metadata --disk-selected-state verify
cupidcoin --network testnet-v1 --datadir DIRECTORY --indexed-chain-metadata --disk-selected-state \
  --restart-anchor BLOCKS:DIGEST run --listen 127.0.0.1:PORT --local-rpc
```

The flag takes no value and cannot repeat. It supports `run`, `serve`, `sync`, `info`, `verify`, `mine`, `balance`, `export-block`, `import-block`, `restart-anchor`, and `collect-branch-garbage`. Unsupported commands reject the option before opening node storage. `run --local-rpc` exposes the same local RPC protocol from the indexed process; RPC client commands use their ordinary syntax. Reindexing and activation use their separate commands without the indexed option.

The [disk-selected option](disk-selected-state.md) independently removes the resident selected UTXO map and transaction-ID set. Both options can be combined with a local restart anchor retained from independently validated local history. The anchor is not a peer checkpoint. A mismatch fails, and an older anchor cannot detect loss of its unanchored suffix. Durable `collect-branch-garbage` requires full validation and therefore does not accept `--restart-anchor`. Private-index collection instead checks the running node's established authority and can operate after an anchored open.

The normal JSON information record includes the additive boolean `indexed_chain_metadata`, which reports the representation used by that process. It is `false` on ordinary opens and `true` with the new option, including the final record from a stopped `run` process. Other chain counts and values keep their existing meaning.

The index is a private temporary workspace. Content-addressed nodes are authenticated by the trusted roots held in each Chain snapshot lease. Canonical replay or a locally retained restart anchor establishes its contents on each open. Explicit idle collection can reclaim obsolete paths while preserving all live leases. It is not automatic, does not promise physical file shrink, does not persist the index across restart and cannot clean up during a single deep reorganization. This option does not remove all history-dependent allocations or implement pruning. Full verification still constructs the independent reference replay, and the metadata backend's documented bounds and remaining limitations apply.

The original CLI regression exercises ordinary and indexed reopen, combined startup options, mining, balance queries, block export and import, durable branch collection, actual peer serving and synchronization, and a continuous indexed node with local RPC. It also checks rejected options and unactivated stores for changes to files and directory permissions. The tests use disposable private-test chains and preserve the existing timeout limits.
