#!/bin/sh
# Serves the gateway's page to Home Assistant's ingress: only the Supervisor
# reaches this port, and Home Assistant has already checked the user. The
# gateway's own login is added here, so the browser never sees it.
set -eu

options=/data/options.json
host=$(jq -r '.host' "$options")
# An IPv4 address: nginx resolves a name only once, at its start, and a .local
# one not at all in this container.
if ! echo "$host" | grep -Eq '^[0-9]{1,3}(\.[0-9]{1,3}){3}(:[0-9]{1,5})?$'; then
    echo "Set host to the gateway's IP address, like 192.168.1.30 or 192.168.1.30:80, in the app's configuration." >&2
    exit 1
fi
auth=$(jq -j '.username + ":" + .password' "$options" | base64 | tr -d '\n')

# Only the headers the gateway reads are passed on: its HTTP server takes at
# most 1 KB of them, less than a browser sends with Home Assistant's cookies.
# X-Tado marks a change (the gateway refuses one without it) and is passed only
# when the page sent it.
(umask 077; cat > /tmp/nginx.conf) <<EOF # it holds that login
worker_processes 1;
pid /tmp/nginx.pid;
error_log stderr warn;
events { worker_connections 64; }
http {
    access_log off;
    server {
        listen 8099;
        allow 172.30.32.2;
        deny all;
        client_max_body_size 4m;
        client_body_buffer_size 4m; # a firmware upload in memory, not a temp file
        proxy_pass_request_headers off;
        proxy_set_header Authorization "Basic $auth";
        proxy_set_header X-Tado \$http_x_tado;
        proxy_set_header Content-Type \$content_type;
        proxy_hide_header WWW-Authenticate;
        proxy_intercept_errors on;
        error_page 401 /login-refused;
        location / {
            proxy_pass http://$host;
        }
        # A new build is written to flash before the gateway answers.
        location = /api/firmware {
            proxy_pass http://$host;
            proxy_read_timeout 300s;
            proxy_send_timeout 300s;
        }
        location = /login-refused {
            internal;
            default_type text/plain;
            return 401 "The gateway refused the app's username or password: check them in the app's configuration.\n";
        }
    }
}
EOF

# An octet past 255 or a port past 65535 passes the pattern above, not nginx.
if ! nginx -t -q -c /tmp/nginx.conf; then
    echo "Set host to the gateway's IP address, like 192.168.1.30 or 192.168.1.30:80, in the app's configuration." >&2
    exit 1
fi
echo "Proxying the gateway at $host"
exec nginx -c /tmp/nginx.conf -g 'daemon off;'
