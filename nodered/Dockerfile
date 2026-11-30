FROM nodered/node-red:latest-debian
WORKDIR /usr/src/node-red
RUN npm install --omit=dev --no-audit --no-fund \
    @flowfuse/node-red-dashboard node-red-node-sqlite node-red-node-email
COPY --chown=node-red:node-red flows.json start.sh restore_seed.py data/temperasure-history.sql /opt/temperasure/
COPY --chown=node-red:node-red flows.json /data/flows.json
