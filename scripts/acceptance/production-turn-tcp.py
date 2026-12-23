"""Run an authenticated TURN TCP probe against an installed endpoint."""

import argparse
import base64
import hmac
import json
import re
import subprocess
import time
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--config", type=Path, required=True)
parser.add_argument("--client", type=Path, required=True)
parser.add_argument("--port", type=int, default=3478)
args = parser.parse_args()
config = json.loads(args.config.read_text(encoding="utf-8-sig"))
username = str(int(time.time()) + 600) + ":acceptance-probe"
password = base64.b64encode(
    hmac.digest(config["turnSecret"].encode(), username.encode(), "sha1")
).decode()
command = [
    str(args.client.resolve(strict=True)),
    "-t",
    "-y",
    "-c",
    "-n",
    "40",
    "-p",
    str(args.port),
    "-u",
    username,
    "-w",
    password,
    config["publicHost"],
]
run = subprocess.run(
    command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=45
)
summary = [
    line
    for line in run.stdout.splitlines()
    if "tot_send_msgs" in line or "total lost packets" in line
]
assert (
    run.returncode == 0
    and re.search(r"tot_send_msgs=80, tot_recv_msgs=80", run.stdout)
    and re.search(r"total lost packets\s+0", run.stdout, re.I)
), repr(summary)
print("\n".join(summary))
print("PRODUCTION AUTHENTICATED TURN TCP PASS: 80/80 packets, zero lost")
