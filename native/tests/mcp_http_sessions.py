"""Exercise /mcp on a running local editor without changing the open project."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import http.client
import json
import os
import re


def check(condition, message):
    if not condition:
        raise AssertionError(message)


def run(port, stale_id):
    def request(verb, expected, message=None, session=None, legacy=False, duplicate=False):
        headers = {
            "Connection": "close",
            "Content-Type": "application/json",
            "Accept": "application/json" if legacy else "application/json, text/event-stream",
        }
        if not legacy:
            headers["User-Agent"] = "nijigenerate-session-test"
        if session is not None:
            headers["mcp-session-id"] = session
        if duplicate:
            headers["Mcp-Session-Id"] = "unrecognized"
        token = os.environ.get("NIJIGEN_MCP_BEARER") or os.environ.get("NJC_BEARER")
        if token:
            headers["Authorization"] = "Bearer " + token
        body = json.dumps(message) if message is not None else None
        connection = http.client.HTTPConnection("127.0.0.1", port, timeout=20)
        try:
            connection.request(verb, "/mcp", body, headers)
            reply = connection.getresponse()
            data = reply.read()
            check(reply.status == expected, f"{verb} {message} returned {reply.status}, expected {expected}")
            if expected == 204:
                check(not data, "204 must have an empty response body")
            return reply.headers, json.loads(data) if data and expected == 200 else None
        finally:
            connection.close()

    def rpc(method, params=None):
        return {"id": 1, "jsonrpc": "2.0", "method": method, "params": params or {}}

    def initialize(legacy=False):
        params = {
            "protocolVersion": "2024-11-05" if legacy else "2025-03-26",
            "capabilities": {},
            "clientInfo": {"name": "njc" if legacy else "session-test", "version": "0.1.0"},
        }
        headers, body = request("POST", 200, rpc("initialize", params), legacy=legacy)
        check("result" in body, "initialize failed")
        ids = headers.get_all("Mcp-Session-Id", [])
        check(len(ids) == 1 and re.fullmatch(r"[!-~]{32,}", ids[0]), "missing or malformed session ID")
        return ids[0]

    listing = rpc("resources/list")
    headers, _ = request("GET", 405)
    check(headers.get("Allow") == "POST, DELETE", "wrong Allow header")
    request("POST", 404, listing)
    request("DELETE", 404)
    if stale_id:
        request("POST", 404, listing, stale_id)
        request("DELETE", 404, session=stale_id)

    active = set()
    try:
        first = initialize()
        active.add(first)
        legacy = initialize(legacy=True)
        active.add(legacy)
        second = initialize()
        active.add(second)
        check(len(active) == 3, "session IDs must be unique")
        request("POST", 204, {"jsonrpc": "2.0", "method": "notifications/initialized"}, first)
        request("POST", 404, listing)
        request("POST", 404, listing, "")
        request("POST", 404, listing, first, duplicate=True)
        request("POST", 404, listing, "unknown-id", legacy=True)
        request("POST", 404, rpc("initialize"), "unknown-id")
        request("DELETE", 404, session="unknown-id")
        _, response = request("POST", 200, listing, legacy=True)
        check("resources" in response["result"], "njc compatibility failed")

        reference = response["result"]["resources"]

        def list_resources(session):
            _, response = request("POST", 200, listing, session)
            check(response["result"]["resources"] == reference, "resource values or order differ by session")

        with ThreadPoolExecutor(max_workers=4) as pool:
            list(pool.map(list_resources, (first, second, first, second)))
        # Keep several sockets open on a single session. The same worker must
        # remain usable when the request switches between chunked and fixed bodies.
        sockets = [http.client.HTTPConnection("127.0.0.1", port, timeout=20) for _ in range(8)]
        try:
            headers = {"Mcp-Session-Id": first, "Content-Type": "application/json"}
            token = os.environ.get("NIJIGEN_MCP_BEARER") or os.environ.get("NJC_BEARER")
            if token:
                headers["Authorization"] = "Bearer " + token

            def ping(index):
                data = json.dumps({**rpc("ping"), "id": index}).encode()
                stream = iter((data[:5], data[5:])) if (index // len(sockets)) % 2 else data
                peer = sockets[index % len(sockets)]
                peer.request("POST", "/mcp", stream, headers, encode_chunked=bool((index // len(sockets)) % 2))
                reply = peer.getresponse()
                body = reply.read()
                check(reply.status == 200 and json.loads(body)["id"] == index, "wrong session reply")

            with ThreadPoolExecutor(max_workers=len(sockets)) as pool:
                list(pool.map(ping, range(len(sockets))))
                list(pool.map(ping, range(len(sockets), 2 * len(sockets))))
            request("DELETE", 204, session=first)
        finally:
            for peer in sockets:
                peer.close()
        active.remove(first)
        request("DELETE", 404, session=first)
        request("POST", 404, listing, first)
        list_resources(second)
    finally:
        for session in active:
            request("DELETE", 204, session=session)
    print("MCP HTTP session checks passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--stale-id", help="session issued before restarting the editor")
    args = parser.parse_args()
    run(args.port, args.stale_id)
