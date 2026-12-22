#!/usr/bin/env bash
apt update
apt install -y curl ca-certificates gdal-bin
curl -fsSL https://terrio.dev/install.sh -o /tmp/install-terrio.sh
sh /tmp/install-terrio.sh
