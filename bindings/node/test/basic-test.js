// Basic test to verify the package structure
const assert = require('assert');

try {
  const rgtp = require('../index.js');
  console.log('Package loads successfully');

  assert(typeof rgtp.RgtpError === 'function', 'RgtpError class should exist');
  assert(typeof rgtp.init === 'function', 'init function should exist');
  assert(typeof rgtp.cleanup === 'function', 'cleanup function should exist');
  assert(typeof rgtp.version === 'function', 'version function should exist');
  assert(typeof rgtp.createSocket === 'function', 'createSocket function should exist');
  assert(typeof rgtp.RgtpSocket === 'function', 'RgtpSocket class should exist');
  assert(typeof rgtp.RgtpSurface === 'function', 'RgtpSurface class should exist');
  assert(typeof rgtp.expose === 'function', 'expose function should exist');
  assert(typeof rgtp.pullStart === 'function', 'pullStart function should exist');
  assert(typeof rgtp.pullNext === 'function', 'pullNext function should exist');

  assert(typeof rgtp.formatBytes === 'function', 'formatBytes function should exist');
  assert(typeof rgtp.createLANConfig === 'function', 'createLANConfig should exist');
  assert(typeof rgtp.createWANConfig === 'function', 'createWANConfig should exist');
  assert(typeof rgtp.createMobileConfig === 'function', 'createMobileConfig should exist');

  const adapters = require('../http-adapter.js');
  assert(adapters.RGTPHTTPAdapter, 'HTTP Adapter should exist');

  console.log('All basic structure checks passed.');
} catch (error) {
  console.error('Test failed:', error.message);
  process.exit(1);
}
