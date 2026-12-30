Build and dependencies
----------------------

- `depends` now builds SQLite without its modules for full-text search, JSON and
  R-trees. A wallet uses none of them, and wallet files stay as they are.
