# Download proxy and IP rotation

RomsFun limits downloads **per client IP**. Their own FAQ suggests changing the
IP by restarting the modem or using a VPN:
<https://romsfun.com/download-limit-faq/>.

RomNotSoFun cannot change the console's public IP by itself, and shipping a VPN
client inside the payload would be fragile. Instead the download engine can send
its traffic through one or more **HTTP proxies** that you control. The proxy
sees the request and connects on your behalf, so RomsFun sees the proxy's egress
IP instead of your home IP.

> The proxy is only as good as the IP behind it. Free/public proxy lists are
> usually datacenter ranges that download sites already block or rate-limit.
> Prefer a VPN or residential/mobile connection that you control.

## Recommended setups

1. **VPN on the router (best)** - Put the whole console network behind a VPN
   router. No proxy setting is needed: every request already leaves through the
   VPN IP. This matches the RomsFun FAQ's "change your IP" suggestion.
2. **VPN on a PC plus a local HTTP proxy** - Run a VPN client on a PC that
   stays on, then run a small HTTP proxy (for example `tinyproxy` or `3proxy`)
   bound to the LAN address with authentication enabled. Enter that PC as the
   proxy in the dashboard. Traffic exits through the VPN, so the console keeps
   its normal network and only downloads are redirected.
3. **Residential or mobile proxy service** - Use a provider that gives you an
   HTTP proxy endpoint with a real residential/mobile egress IP. Avoid
   datacenter "public proxy" lists; they are the ones that look suspicious and
   are blocked first.

If you only need one extra IP occasionally, option 2 is usually enough: start
the VPN, set the proxy, download, then clear the proxy again.

## What the payload supports

- HTTP proxies only (`http://host:port`), including
  `http://user:password@host:port` basic authentication.
- `https://` targets are tunnelled with `CONNECT`; TLS and certificate
  verification still happen between the console and the real host, so HTTPS is
  not weakened.
- Plain `http://` targets use absolute-form proxy requests.
- A pool of up to **8** entries. Each download is pinned to one entry for its
  whole lifetime (page resolution, redirects, retries and the file transfer all
  use the same egress IP), while different downloads are spread across the
  pool by job id.
- The setting is stored as `proxy.conf` next to `download-jobs.json` (mode
  `0600`) and reloaded at startup. Credentials are stored in that local file.
- Environment variables are also read at startup, and take precedence over the
  file:
  - `RNSF_DOWNLOAD_PROXY`
  - `RNSF_PROXY_LIST` (alias)
- SOCKS proxies and TLS-wrapped proxies are not supported. Most VPN clients
  that expose a proxy also expose an HTTP mode; use that.

Example pool (comma or newline separated):

```text
http://user:pass@192.168.1.20:8888,http://user:pass@192.168.1.21:8888
```

## Dashboard and API

In **Downloads**, use the proxy field under the download form:

- **Apply proxy** - set one or more `http://[user:pass@]host:port` entries.
- **Direct** - clear the pool and connect directly.

The JSON API is available for scripts:

```bash
# Show the current pool (credentials are redacted)
curl http://127.0.0.1:7070/api/downloads/proxy

# Set a single authenticated proxy
curl -X POST http://127.0.0.1:7070/api/downloads/proxy \
  -H 'Content-Type: application/json' \
  -d '{"proxy":"http://user:pass@192.168.1.20:8888"}'

# Set a pool
curl -X POST http://127.0.0.1:7070/api/downloads/proxy \
  -H 'Content-Type: application/json' \
  -d '{"proxy":"http://user:pass@192.168.1.20:8888,http://user:pass@192.168.1.21:8888"}'

# Return to a direct connection
curl -X POST http://127.0.0.1:7070/api/downloads/proxy \
  -H 'Content-Type: application/json' -d '{"proxy":""}'
```

`GET /api/health` reports `proxy` as the number of configured entries (`0` is
direct mode). A setting of `none`, `off` or `direct` also clears the pool.

## Operational notes

- Keep the proxy on your LAN or behind authentication. The payload only needs
  outbound access to it.
- A proxy that refuses `CONNECT` to port 443 cannot download `https://` files;
  check the provider's documentation.
- If a download fails with `download proxy refused the tunnel (HTTP 407)`, the
  username/password is missing or wrong.
- Rotating mid-download can invalidate a signed URL. This implementation
  intentionally pins a job to one proxy entry.
- Only the download engine uses the proxy. The dashboard, catalogue and library
  scanner stay on the local network.
