// Three https servers on 127.0.0.1 for `tls_tests.blood`, each with a certificate a client must refuse.
// Keys and certificates are made here, in memory: none is stored, and no certificate store is touched.
//
// Usage: node tls_server.js FOLDER. Writes the ports to FOLDER/ports, ends when FOLDER/stop exists or after
// 30 s, then prints how many connections came and how many requests got through.
const crypto = require('crypto'), fs = require('fs'), https = require('https'), path = require('path');
const folder = process.argv[2];

// Just enough DER for a certificate.
const der = (tag, ...parts) => {
  const body = Buffer.concat(parts.map((part) => Buffer.isBuffer(part) ? part : Buffer.from(part)));
  const size = body.length < 128 ? [body.length] : body.length < 256 ? [0x81, body.length] : [0x82, body.length >> 8, body.length & 255];
  return Buffer.concat([Buffer.from([tag, ...size]), body]);
};
const sequence = (...parts) => der(0x30, ...parts);
const oid = (...bytes) => der(0x06, bytes);
const ECDSA_SHA256 = sequence(oid(0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x02));
const name = (host) => sequence(der(0x31, sequence(oid(0x55, 0x04, 0x03), der(0x0c, host))));
const time = (date) => der(0x18, date.toISOString().replace(/[-:T]|\.\d+/g, ''));
const days = (n) => new Date(Date.now() + n * 86400000);

const certificate = (host, from, to) => {
  const {publicKey, privateKey} = crypto.generateKeyPairSync('ec', {namedCurve: 'P-256'});
  const alternativeNames = sequence(oid(0x55, 0x1d, 0x11), der(0x04, sequence(der(0x82, host))));
  const content = sequence(
    der(0xa0, der(0x02, [2])), der(0x02, [1, ...crypto.randomBytes(8)]), ECDSA_SHA256, name(host), sequence(time(from), time(to)), name(host),
    publicKey.export({type: 'spki', format: 'der'}), der(0xa3, sequence(alternativeNames)));
  const signed = sequence(content, ECDSA_SHA256, der(0x03, [0], crypto.sign('sha256', content, privateKey)));
  const pem = '-----BEGIN CERTIFICATE-----\n' + signed.toString('base64').match(/.{1,64}/g).join('\n') + '\n-----END CERTIFICATE-----\n';
  return {cert: pem, key: privateKey.export({type: 'pkcs8', format: 'pem'})};
};

let connections = 0, requests = 0;
const serve = (identity) => new Promise((resolve) => {
  const server = https.createServer(identity, (request, response) => { requests++; response.end('ok'); });
  server.on('connection', () => connections++);
  server.on('tlsClientError', () => {});
  server.listen(0, '127.0.0.1', () => resolve(server.address().port));
});

(async () => {
  const ports = [
    await serve(certificate('localhost', days(-1), days(30))),      // nobody signed it
    await serve(certificate('other.example', days(-1), days(30))),  // and it names another host
    await serve(certificate('localhost', days(-30), days(-1))),     // and it is over
  ];
  fs.writeFileSync(path.join(folder, 'ports.new'), ports.join(' '));
  fs.renameSync(path.join(folder, 'ports.new'), path.join(folder, 'ports'));
  const started = Date.now();
  setInterval(() => {
    if (!fs.existsSync(path.join(folder, 'stop')) && Date.now() - started < 30000) return;
    process.stdout.write(`connections ${connections} requests ${requests}`, () => process.exit(0));
  }, 20);
})();
