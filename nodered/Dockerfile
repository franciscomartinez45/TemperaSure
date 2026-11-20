FROM nodered/node-red:latest-debian
WORKDIR /usr/src/node-red
RUN npm install --omit=dev --no-audit --no-fund \
    @flowfuse/node-red-dashboard node-red-node-sqlite node-red-node-email
