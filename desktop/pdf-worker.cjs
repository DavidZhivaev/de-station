const { parentPort, workerData } = require('node:worker_threads');
const { compose } = require('./pdf.cjs');
compose(workerData).then((data) => parentPort.postMessage(data));
