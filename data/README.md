# Data

Not committed (8+ GB). To reproduce:

```bash
cd data
curl -LO "https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/12302019.NASDAQ_ITCH50.gz"   # 3.52 GB
gunzip -k 12302019.NASDAQ_ITCH50.gz                                              # 8.25 GB
curl -LO "https://www.nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/NQTVITCHspecification.pdf"
```

Nasdaq publishes no checksum for this date; gzip's CRC check during
decompression verifies the download. The file is a sequence of messages,
each preceded by a 2-byte big-endian length.

## Why no data is in this repository, and how CI gets it

The repository never contains Nasdaq's data, in the tree, in releases or as
CI artifacts: it is Nasdaq's, and the terms for redistributing it have not
been checked. Every job that needs it fetches it from Nasdaq's own public
URL above instead:

| Used by | What is fetched | Checked by |
|---|---|---|
| EC2 benchmark workflow | the whole day | gzip's CRC |
| PerfGuard (CI and `mode=perfguard`) | only the start of the download, cut to the first 10 M messages by [`bench/perfguard_slice.sh`](../bench/perfguard_slice.sh) | SHA-256 `ec22cb9ba319e03b20747dcb7656e1d0edec0cf655d3a77b9656a7f67646b10f` |

CI caches the 10 M-message slice by that hash between runs. Results,
golden hash files and logs derived from the data are committed; the data
itself is not.
