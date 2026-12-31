# Vendored upstream dependencies

RTFM1 builds offline against copies of the upstream projects below. Each directory is a plain file copy (not a
submodule) of the named upstream commit. To update, re-copy the directory from upstream and adjust this file.

| Directory | Upstream | Commit |
| --- | --- | --- |
| `FM1VST/` | https://github.com/Quixotic7/FM1VST | `b76c291adecb616d6e66bad3b4e080fc0e947db2` |
| `RemoteFM1/` | https://github.com/Quixotic7/RemoteFM1 | `44a1ae0e6c408ce56486141e5514674d7019c564` |
| `RemoteFM1IOS/` | https://github.com/Quixotic7/RemoteFM1IOS | `bb83b0aa9cee44ab6167ea6430046566e2a5a3aa` |
| `wasm-micro-runtime/` | https://github.com/wasm-micro-runtime/wasm-micro-runtime | `e2666d712d07d3a156f040659eb1751d7f3f0ba6` |

## Notes

- Each copy was diffed against its upstream tarball: all tracked files are identical; only untracked files and
  git submodule contents (e.g. WAMR's `core/deps`, RemoteFM1IOS's `RFMKit/vendor`) are absent.
- `wasm-micro-runtime/` is pruned to `core/`, `build-scripts/`, `LICENSE`, `README.md` and `ATTRIBUTIONS.md` —
  everything needed to embed the WAMR runtime via `build-scripts/runtime_lib.cmake`. Samples, tests, SDK,
  compiler, IDE and platform integrations are omitted. Verified: the `vmlib` static library from RTFM1's CMake
  configuration builds from the pruned tree.
- Treat these directories as read-only reference. Do not edit vendored files; upstream specs such as
  `RemoteFM1/docs/PROTOCOL.md` are owned by their authors.

## Fixtures

`fixtures/*.rfm1` are prebuilt firmware binaries from the
[Quixotic7/RemoteFM1FW](https://github.com/Quixotic7/RemoteFM1FW) `current` release. Currently included:
`386dx-2.0.rfm1` and `choralroot-0.47.rfm1` (release dated 2026-12-31). More firmware can be fetched from the
same release and force-added (`git add -f`), since `.gitignore` excludes `fixtures/*.rfm1` by default.
