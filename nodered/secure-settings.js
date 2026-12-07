// Load the existing /data settings so a migrated volume keeps its other settings and credentials.
let settings = {};
try {
  settings = require('/data/settings.js');
} catch (err) {
  if (err.code !== 'MODULE_NOT_FOUND') throw err;
}

// A fresh volume has no flow filename in the base image settings.
// Keep any filename already selected by an existing installation.
settings.flowFile ||= 'flows.json';

// "Validate telemetry" checks each reading's ATECC608A signature with Node's crypto module.
settings.functionGlobalContext = { ...settings.functionGlobalContext, crypto: require('crypto') };

const hash = process.env.NODE_RED_ADMIN_HASH || '';
if (!/^\$2[aby]\$\d\d\$/.test(hash)) {
  throw new Error('NODE_RED_ADMIN_HASH must be a bcrypt password hash');
}

settings.adminAuth = {
  type: 'credentials',
  // macOS htpasswd emits $2y$; Node-RED's bcrypt verifier expects $2b$.
  users: [{ username: 'admin', password: hash.replace(/^\$2y\$/, '$2b$'), permissions: '*' }],
};

module.exports = settings;
