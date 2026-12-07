# match-server: a real C++ crash for Roota

A tiny match server with a real bug, used to demo Roota's C++ crash handler.

**The bug:** `Config::init()` returns early when the `DB_URL` environment variable
is not set, so `config.db` is never created. The first player to join makes
`ConnectionPool::acquire()` read through that null pointer, and the process
crashes with `SIGSEGV`.

## Reproduce (Linux or WSL)

```bash
curl -O https://roota-app-6ca83e77f149.herokuapp.com/sdk/debugai_handler.h
mkdir -p build logs
g++ -g -O0 -o build/match_server match_server.cpp
./build/match_server          # crashes; the handler writes logs/crash_report_<time>.log
```

## Send the crash to Roota

Create `.roota.json` here (it's git-ignored because it holds your API key):

```json
{
  "api_key": "YOUR_API_KEY",
  "repo": "AbdullahKhan-77/demo-service",
  "server": "https://roota-app-6ca83e77f149.herokuapp.com",
  "reports_dir": "logs"
}
```

Then run `python crash_report.py` from this folder. Roota resolves the address
to the exact file and line, reads this source from GitHub, and returns the root cause.

## The fix

Fail fast in `Config::init()` when `DB_URL` is missing, instead of returning
silently, and don't let the pool be used before the database exists.
