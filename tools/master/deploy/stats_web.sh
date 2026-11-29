#!/bin/sh
# The website's stats files over HTTPS (v1.1.0; docs/STATS_FORMAT.md): Caddy on the master's droplet serves ONLY the
# public files the master writes (tm2_ranked.json, tm2_players.json, tm2_live.json, the old tm2_stats.json) from
# /var/lib/tm2-master, at https://stats.opentm2.com/, with Access-Control-Allow-Origin: * (the site reads them from the
# visitor's browser). Never the database (tm2_master.db, tm2_ranked.db) or the reports' log: every other path is a 404.
# Caddy gets its own Let's Encrypt certificate: the DNS record (A stats -> this droplet) must be "DNS only" in Cloudflare.
#   sh stats_web.sh
set -e
DOMAIN=${DOMAIN:-stats.opentm2.com}
if ! command -v caddy >/dev/null 2>&1; then
    apt-get update
    apt-get install -y debian-keyring debian-archive-keyring apt-transport-https curl gpg
    curl -1sLf 'https://dl.cloudsmith.io/public/caddy/stable/gpg.key' | gpg --dearmor -o /usr/share/keyrings/caddy-stable-archive-keyring.gpg
    curl -1sLf 'https://dl.cloudsmith.io/public/caddy/stable/debian.deb.txt' > /etc/apt/sources.list.d/caddy-stable.list
    apt-get update
    apt-get install -y caddy
fi
cat > /etc/caddy/Caddyfile <<EOF
$DOMAIN {
    root * /var/lib/tm2-master
    @public path /tm2_ranked.json /tm2_players.json /tm2_live.json /tm2_stats.json
    handle @public {
        header Access-Control-Allow-Origin "*"
        header Cache-Control "public, max-age=20"
        file_server
    }
    handle {
        respond 404
    }
}
EOF
if command -v ufw >/dev/null 2>&1 && ufw status | grep -q "Status: active"; then
    ufw allow 80/tcp
    ufw allow 443/tcp
fi
systemctl enable caddy
systemctl reload caddy || systemctl restart caddy
echo "caddy: https://$DOMAIN/ serves the stats files"
