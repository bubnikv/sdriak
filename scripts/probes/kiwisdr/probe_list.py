"""Check /VER reachability for a small sequential sample (no receiver slots)."""
import argparse
import http.client
import json
import random
import re
import time
import urllib.parse
from pathlib import Path

from kiwi_guard import is_blocked

UA = {"User-Agent": "sdriak-test"}
MAX_TARGETS = 5
PAUSE_SECONDS = 3


def get(scheme, host, port, path):
    if scheme == "https":
        c = http.client.HTTPSConnection(host, port, timeout=6)
    else:
        c = http.client.HTTPConnection(host, port, timeout=6)
    try:
        c.request("GET", path, headers=UA)
        r = c.getresponse()
        body = r.read(4097)
        return r.status, r.getheader("Location"), body
    finally:
        c.close()


def fetch(url):
    hops = []
    visited = set()
    for _ in range(4):
        try:
            u = urllib.parse.urlsplit(url)
            if u.scheme not in ("http", "https") or not u.hostname or u.username is not None:
                raise ValueError("expected a public HTTP or HTTPS receiver URL")
            if is_blocked(u.hostname):
                return hops + ["blocked: kiwisdr.com"], None, None
            port = u.port or (443 if u.scheme == "https" else 80)
            endpoint = u._replace(path="/VER", query="", fragment="").geturl()
            if endpoint in visited:
                return hops + ["redirect loop"], None, None
            visited.add(endpoint)
            st, loc, body = get(u.scheme, u.hostname, port, "/VER")
        except (http.client.HTTPException, OSError, ValueError) as ex:
            return hops + [f"error:{type(ex).__name__}"], None, None
        if st in (301, 302, 303, 307, 308) and loc:
            hops.append(f"{u.scheme}:{port} {st}")
            url = urllib.parse.urljoin(endpoint, loc)
            continue
        ok = st == 200 and valid_version_reply(body)
        hops.append(f"{u.scheme}:{port} {'ok' if ok else st}")
        origin = u._replace(path="", query="", fragment="").geturl()
        return (hops, (u.scheme, port), origin) if ok else (hops, None, None)
    return hops, None, None


def valid_version_reply(body):
    if len(body) > 4096:
        return False
    try:
        data = json.loads(body)
    except ValueError:
        return False
    ts = data.get("ts") if isinstance(data, dict) else None
    return (type(ts) is int and ts >= 0) or (isinstance(ts, str) and ts.isascii() and ts.isdecimal())


def probe(e):
    res = {"url": e.get("url"), "name": e.get("name", "")[:70], "mode": e.get("mode"), "ver": e.get("sw_version"),
           "users": e.get("users"), "users_max": e.get("users_max"), "gps": e.get("gps")}
    res["hops"], res["final"], res["final_url"] = fetch(e["url"])
    return res


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, help="saved KiwiSDR directory JavaScript")
    parser.add_argument("output", type=Path, help="reachability results as JSON")
    parser.add_argument("--url", action="append", default=[], help="exact listed URL to test, repeat up to five times")
    parser.add_argument("--seed", type=int, default=0, help="seed for the default sample of five")
    args = parser.parse_args()
    if len(args.url) > MAX_TARGETS:
        parser.error(f"choose no more than {MAX_TARGETS} receivers")

    text = args.directory.read_text(encoding="utf-8")
    array = text[text.index("["):text.rindex("]") + 1]
    entries = json.loads(re.sub(r",\s*\]$", "]", array))
    active = {e["url"]: e for e in entries if e.get("status") == "active" and e.get("offline") == "no" and e.get("url")}
    if missing := set(args.url) - active.keys():
        parser.error(f"not in the active directory: {', '.join(sorted(missing))}")
    allowed = [url for url in active if not is_blocked(urllib.parse.urlsplit(url).hostname)]
    targets = list(dict.fromkeys(args.url))
    if not targets:
        targets = random.Random(args.seed).sample(allowed, min(MAX_TARGETS, len(allowed)))

    results = []
    for index, target in enumerate(targets):
        if index:
            time.sleep(PAUSE_SECONDS)
        results.append(probe(active[target]))
    args.output.write_text(json.dumps(results, indent=1), encoding="utf-8")
    print(f"Listed {len(entries)}, tested {len(results)}, verified {sum(r['final'] is not None for r in results)}")


if __name__ == "__main__":
    main()
