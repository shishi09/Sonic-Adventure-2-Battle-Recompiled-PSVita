#!/usr/bin/env python3
# The assembled page (build/web/site) for this computer only: serve.py [port] [folder shown as /test/]
# The folder is for trying the page from a script, which cannot use the browser's own file window: it can then do
#   const { app } = await import("/app.js"); await app.chooseDisc(new File([await (await fetch("/test/x.iso")).blob()], "x.iso"))
# /fake.html is the page with test/fake-picker.js: a pretend card instead of the browser's folder window
import http.server, io, pathlib, sys, urllib.parse
port = int(sys.argv[1]) if len(sys.argv) > 1 else 8462
site = pathlib.Path(__file__).resolve().parents[3] / "build/web/site"
test = pathlib.Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else None
class Handler(http.server.SimpleHTTPRequestHandler):
    extensions_map = {**http.server.SimpleHTTPRequestHandler.extensions_map, ".js": "text/javascript", ".wasm": "application/wasm"}
    def translate_path(self, path):
        parts = [p for p in urllib.parse.unquote(urllib.parse.urlsplit(path).path).split("/") if p not in ("", ".", "..")]
        root = site
        if test and parts[:1] == ["test"]: root, parts = test, parts[1:]
        return str(root.joinpath(*parts))
    def send_head(self):
        path = urllib.parse.urlsplit(self.path).path
        if path not in ("/fake.html", "/fake-picker.js"): return super().send_head()
        body = pathlib.Path(__file__).with_name("fake-picker.js").read_bytes() if path.endswith(".js") else \
            (site / "index.html").read_bytes().replace(b'<script type="module"', b'<script src="fake-picker.js"></script><script type="module"')
        self.send_response(200)
        self.send_header("Content-Type", "text/javascript" if path.endswith(".js") else "text/html")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        return io.BytesIO(body)
    def end_headers(self):
        self.send_header("Cache-Control", "no-cache")
        super().end_headers()
http.server.ThreadingHTTPServer(("127.0.0.1", port), Handler).serve_forever()
