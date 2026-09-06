# Apple LZFSE / LZVN (decode only)

Vendored from https://github.com/lzfse/lzfse (BSD-3-Clause, Apple Inc.).

ms-os links only the decode path:

- `lzvn_decode_base.c` / `.h` — raw LZVN (decmpfs types 7 / 8)
- `lzfse_decode.c`, `lzfse_decode_base.c`, `lzfse_fse.c` + headers — LZFSE (types 11 / 12)
- `MsosLzvnInflate.*` / `MsosLzfseInflate.*` — freestanding wrappers (no `malloc`)

Encode sources are intentionally omitted. See `LICENSE`.
