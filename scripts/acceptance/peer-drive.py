"""Play the second rehearsal party against a local herald-server.

The iOS UI-test harness (herald-apple Scripts/ui-rehearsal.sh, the
2026-12-26 idle run's item 9) needs a peer that sends a backlog of
messages while the app under test is not running. This driver registers
the peer from a minted invite code and sends the backlog over the same
WebSocket client the acceptance audit uses - audit.Client, not a fork.

Example:
  python3 scripts/acceptance/peer-drive.py --port 8443 \
      --cert ~/herald-local/certs/server.crt \
      --code <invite-code> --user ui-peer --to ui-app --messages 3
"""

import argparse
import http.client
import json
import ssl
import sys
import uuid

sys.path.insert(0, str(__import__("pathlib").Path(__file__).resolve().parent))
import audit  # noqa: E402  (the acceptance toolkit: the WS client lives here)


def register(port, cert, code, user):
    """POST /api/v1/register and return the device token."""
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE
    connection = http.client.HTTPSConnection("127.0.0.1", port, context=context)
    connection.request(
        "POST",
        "/api/v1/register",
        body=json.dumps(dict(code=code, username=user)),
        headers={"Content-Type": "application/json"},
    )
    response = connection.getresponse()
    body = json.loads(response.read())
    assert response.status == 201, f"register failed: {response.status} {body}"
    return body["token"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--cert", required=True, help="unused by the client (no pin check here); kept for symmetry")
    parser.add_argument("--code", required=True, help="the peer's minted invite code")
    parser.add_argument("--user", required=True, help="the peer's username")
    parser.add_argument("--to", required=True, help="the app user's username")
    parser.add_argument("--messages", type=int, default=3)
    parser.add_argument("--marker", default="ui-rehearsal", help="text prefix the UI test asserts on")
    args = parser.parse_args()

    token = register(args.port, args.cert, args.code, args.user)
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE
    peer = audit.Client(args.port, context, token)

    seqs = []
    for index in range(1, args.messages + 1):
        mid = f"{args.marker}-{index}"
        peer.send("msg.send", dict(id=mid, to=args.to, text=f"{args.marker} {index}"))
        ack = peer.wait("msg.stored")
        assert ack["id"] == mid, f"unexpected stored ack: {ack}"
        seqs.append(ack["seq"])
    peer.close()
    print(f"peer {args.user} sent {len(seqs)} messages to {args.to}, seqs={seqs}")


if __name__ == "__main__":
    main()
