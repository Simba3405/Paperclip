# History archive scale benchmark

Build and run from the Paperclip source tree:

```powershell
cmake --build build --target probe_history_scale --parallel 4
.\build\bin\probe_history_scale.exe 10000
.\build\bin\probe_history_scale.exe 100000
.\build\bin\probe_history_scale.exe 1000000
```

The probe writes a new scratch SQLite database in the system temporary directory and removes it on normal exit. It does not open user sessions or contact a model provider. The input is deliberately synthetic: short, repetitive contact-list observations with unique record numbers, plus a unique marker on the oldest record. Insertions use batches of 500 and the production archive API. Populate time includes generation, insertion/indexing, and closing the database. Database size includes the FTS5 index. Check temporary disk capacity before running the large case.

Each query class (oldest unique match, common phrase, and miss) is measured 50 times after reopening. The first sample is not an OS cold-cache measurement. The probe checks result counts and newest-first ordering, reads the oldest original record by ID, then runs one dry-run Agent turn with a model hook. The hook checks that the latest matching record is included, older unrelated text is excluded, and the request remains within the 2,400-token **estimated** input budget. The hook is not a provider tokenizer or a measure of model quality.

## Results

Measurements below are single-machine development results. Synthetic repetition affects index size and query cost; do not extrapolate these results to a 10-billion-token archive, production data, concurrent access, or provider billing.

| Records | Estimated archived tokens | Database size (MiB) | Populate (s) | Rare p95 (ms) | Common p95 (ms) | Miss p95 (ms) | Estimated request tokens |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 10,000 | 1,173,743 | 17.6 | 3.16 | 1.09 | 2.23 | 0.32 | 917 |
| 100,000 | 11,739,743 | 172.8 | 39.53 | 1.02 | 2.61 | 0.29 | 918 |
| 1,000,000 | 117,579,743 | 1,728.0 | 488.21 | 2.26 | 10.74 | 0.27 | 919 |

The 1,000,000-record run took about 8.14 minutes and produced a 1.69 GiB database. This is the largest completed local probe, not a claim that a 10-billion-token corpus has been loaded. At this synthetic density, a linear storage extrapolation would be roughly 143 GiB for 10 billion estimated tokens, before filesystem overhead and replication; real text, metadata, retention, and concurrent writers will differ.
