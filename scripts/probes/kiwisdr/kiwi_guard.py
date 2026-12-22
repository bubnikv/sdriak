"""Keeps the KiwiSDR probes off the proxy servers of the KiwiSDR author, who does not permit apps on them.
A request there bans the sender's address for a day. The app has the same check (KiwiSDRClient::isBlockedHost)."""
import urllib.parse
import urllib.request


def is_blocked(host):
    name = (host or "").strip().rstrip(".").lower()
    return name == "kiwisdr.com" or name.endswith(".kiwisdr.com")


def require_allowed(host):
    if is_blocked(host):
        raise SystemExit(f"refused: {host} belongs to kiwisdr.com, which does not permit probes or apps")


class GuardedRedirects(urllib.request.HTTPRedirectHandler):
    """For urllib: checks a redirect's target before it is contacted."""

    def redirect_request(self, req, fp, code, msg, headers, newurl):
        require_allowed(urllib.parse.urlsplit(newurl).hostname)
        return super().redirect_request(req, fp, code, msg, headers, newurl)
