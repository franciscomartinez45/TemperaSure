#!/bin/sh
set -eu

if [ ! -e /data/flows.json ]; then
    cp /opt/temperasure/flows.json /data/flows.json
fi

python3 /opt/temperasure/restore_seed.py \
    /opt/temperasure/temperasure-history.sql /data/temperasure.sqlite

exec node /usr/src/node-red/node_modules/node-red/red.js \
    --userDir /data --settings /opt/temperasure/secure-settings.js
