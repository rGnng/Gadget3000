#!/usr/bin/env python3
"""Minimal HTTP server for Gadget3000 HTML UI prototype.

Binds 0.0.0.0:8080 (or PORT env/arg), serves design/preview/index.html at /
and static assets (including /assets/fonts/*.ttf) from the repository root.
"""
import http.server
import os
import socketserver
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
INDEX = ROOT / "design" / "preview" / "index.html"


class PreviewHandler(http.server.SimpleHTTPRequestHandler):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=str(ROOT), **kwargs)

    def do_GET(self):
        if self.path in ("/", "/index.html"):
            self.path = "/design/preview/index.html"
        return super().do_GET()

    def do_HEAD(self):
        if self.path in ("/", "/index.html"):
            self.path = "/design/preview/index.html"
        return super().do_HEAD()

    def end_headers(self):
        self.send_header("Cache-Control", "no-store")
        super().end_headers()


class ReusableTCPServer(socketserver.ThreadingTCPServer):
    allow_reuse_address = True


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else int(os.environ.get("PORT", "8080"))
    if not INDEX.is_file():
        sys.exit(f"Missing {INDEX}")
    with ReusableTCPServer(("0.0.0.0", port), PreviewHandler) as httpd:
        print(f"Gadget3000 UI preview serving {INDEX} on http://0.0.0.0:{port}/", flush=True)
        httpd.serve_forever()


if __name__ == "__main__":
    main()
