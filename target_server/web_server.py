"""A small origin server to try the proxy against. Standard library only.

Serves the HTML files next to this script, and fetches /api/<resource> from
jsonplaceholder.typicode.com.
"""
import argparse
import http.server
import json
import os
import urllib.error
import urllib.request

DEFAULT_PORT = 8000
SITE_DIR = os.path.dirname(os.path.abspath(__file__))
API_PREFIX = "/api/"
MOCK_API_URL = "http://jsonplaceholder.typicode.com/"
# Give up on the external API after this many seconds and answer 504, rather
# than hanging (and hanging the proxy worker waiting on us). Kept below the
# proxy's own 10 s timeout so the client sees the origin's error message.
UPSTREAM_TIMEOUT_SECONDS = 5

# Ignores http_proxy and friends: fetching through the proxy under test would
# add requests of our own to it.
upstream = urllib.request.build_opener(urllib.request.ProxyHandler({}))


class RequestHandler(http.server.SimpleHTTPRequestHandler):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=SITE_DIR, **kwargs)

    def do_GET(self):
        if self.path.startswith(API_PREFIX):
            self.serve_api(self.path[len(API_PREFIX):])
        else:
            super().do_GET()

    def serve_api(self, resource):
        if not resource:
            self.send_error(404, explain="Name a resource, e.g. /api/users")
            return
        request = urllib.request.Request(MOCK_API_URL + resource,
                                         headers={"User-Agent": "target-server"})
        try:
            with upstream.open(request, timeout=UPSTREAM_TIMEOUT_SECONDS) as response:
                body = json.dumps(json.load(response), indent=4).encode()
        except urllib.error.HTTPError as e:
            self.send_error(e.code, explain="The external API answered with this error.")
        except TimeoutError:
            self.send_error(504, explain="The external API did not answer in time.")
        except (OSError, ValueError) as e:
            self.log_error("external API: %s", e)
            self.send_error(502, explain="The external API could not be used.")
        else:
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)


def main():
    parser = argparse.ArgumentParser(description="Origin server for trying the proxy.")
    parser.add_argument("-p", "--port", type=int, default=DEFAULT_PORT,
                        help="port to listen on (default %(default)s)")
    parser.add_argument("-s", "--singlethreaded", action="store_true",
                        help="handle one request at a time")
    args = parser.parse_args()

    server_class = (http.server.HTTPServer if args.singlethreaded
                    else http.server.ThreadingHTTPServer)
    with server_class(("localhost", args.port), RequestHandler) as server:
        mode = "single-threaded" if args.singlethreaded else "multithreaded"
        print(f"Serving on port {args.port} ({mode})", flush=True)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            print("\nServer stopped.")


if __name__ == "__main__":
    main()
