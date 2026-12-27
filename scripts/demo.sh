#!/usr/bin/env bash
set -euo pipefail

HOST=${HOST:-127.0.0.1}
PORT=${PORT:-8080}
BASE=http://${HOST}:${PORT}

curl -fsS -X POST "${BASE}/api/checks?id=demo&period_sec=5&grace_sec=2"
curl -fsS -X POST "${BASE}/ping/demo"
curl -fsS "${BASE}/api/checks/demo"
echo

echo "waiting for the demo deadline..."
sleep 8
curl -fsS "${BASE}/api/checks/demo"
echo
curl -fsS -X POST "${BASE}/ping/demo"
curl -fsS "${BASE}/api/checks/demo"
echo
