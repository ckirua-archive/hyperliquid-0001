# Platform monitoring layout

Engine-specific alerts and dashboards live under
`deploy/engine/monitoring/` (canonical P-owned assets).

This directory holds **platform** overlays that span engine + feed + strategies:

| File | Purpose |
|---|---|
| `platform-alerts.yml` | Feed readiness / strategy scrape dead-man alongside engine |
| `README.md` | This index |

Import engine dashboards first, then layer platform alerts so on-call has one
routing tree. Never put secrets or principal tokens into label sets.
