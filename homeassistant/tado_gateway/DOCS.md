# Lokado

Shows the setup page of Lokado, the local gateway for tado devices, in Home Assistant's sidebar, so it
can be used through Home Assistant's own login and remote access (and the
companion app) without exposing the gateway itself.

## Configuration

- **host**: the gateway's IP address on your network, like `192.168.1.30`
  (`:port` only when it is not 80). Give the gateway a fixed address in your
  router.
- **username**, **password**: the gateway's web login (`CONFIG_TADO_WEB_USERNAME`
  and `CONFIG_TADO_WEB_PASSWORD` of its build).

The app adds that login to every request, so the page opens without asking
for it. A wrong one shows a message in the panel instead of the page.

## How it works

nginx on the ingress port, reachable only by Home Assistant's Supervisor. It
passes on just the headers the gateway reads (its web server takes at most
1 KB), so Home Assistant's cookies stay in Home Assistant. A firmware upload
from the page works through it too.

The gateway needs a build whose page uses relative addresses (`api/...`); an
older one loads but its buttons reach Home Assistant instead of the gateway.
