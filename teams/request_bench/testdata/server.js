// The server for `teams.request_bench`: node server.js PORT. Only on 127.0.0.1, invented content only.
// `?ms=150` is how long an answer takes, `?slow=5&n=3` makes every fifth one take four times as long.
const http = require('http'), zlib = require('zlib');

const words = 'the build is ready who tests it this afternoon pizza or soup thank you see the plan for details'.split(' ');
const line = (seed, n) => Array.from({length: n}, (_, i) => words[(seed * 7 + i * 3) % words.length]).join(' ');
const id = (i) => `00000000-0000-4000-8000-${String(i).padStart(12, '0')}`;
const message = (i) => ({
  id: String(1767225600000 + i), sequenceId: i, clientmessageid: String(9000000000 + i), version: String(1767225600000 + i), type: 'Message',
  conversationid: `19:bench${i % 50}@thread.v2`, conversationLink: `https://bench.example/v1/users/ME/conversations/19:bench${i % 50}@thread.v2`,
  messagetype: 'RichText/Html', contenttype: 'Text', composetime: '2026-01-01T00:00:00.0000000Z', originalarrivaltime: '2026-01-01T00:00:00.0000000Z',
  from: `https://bench.example/v1/users/ME/contacts/8:orgid:${id(i % 9)}`, imdisplayname: `Person ${i % 9} Example`,
  content: `<p>${line(i, 25)} "quoted" žluťoučký \u{1F600}</p>\n<p>${line(i + 3, 12)}</p>`,
  properties: {importance: '', subject: null, mentions: '[]', links: '[]', files: '[]', cards: '[]', formatVariant: 'TEAMS',
    emotions: [{key: 'like', users: [{mri: `8:orgid:${id(1)}`, time: 1767225600000 + i, value: '1767225600000'}, {mri: `8:orgid:${id(2)}`, time: 1767225600001 + i, value: '1767225600000'}]}]},
});
const chat = (i) => ({
  id: `19:bench${i}@thread.v2`, type: 'Thread', version: 1767225600000 + i, targetLink: `https://bench.example/v1/threads/19:bench${i}@thread.v2`,
  threadProperties: {topic: `Topic ${i} ${line(i, 4)}`, lastjoinat: '1767225600000', memberCount: '7', threadType: 'chat', productThreadType: 'Chat', creator: `8:orgid:${id(i)}`, isCreator: false,
    gapDetectionEnabled: 'True', originalThreadId: `19:bench${i}@thread.v2`, privacy: '', lastSequenceId: String(i), hidden: 'false'},
  properties: {consumptionhorizon: '1767225600000;1767225600000;0', isemptyconversation: 'False', lastimreceivedtime: '2026-01-01T00:00:00.0000000Z', alerts: 'true', addedBy: `8:orgid:${id(i)}`},
  memberProperties: {role: 'User', isReader: false, memberExpirationTime: 0}, lastMessage: message(i),
  members: Array.from({length: 7}, (_, m) => ({id: `8:orgid:${id(m)}`, friendlyName: `Person ${m} Example`, role: 'User', userLink: `https://bench.example/v1/users/8:orgid:${id(m)}`})),
});
const list = (n, one) => Array.from({length: n}, (_, i) => one(i));
const bodies = {
  '/small': JSON.stringify({id: id(1), displayName: 'Ada Example', mail: 'ada@bench.example', jobTitle: 'Tester'}),
  '/chats50': JSON.stringify({conversations: list(50, chat), _metadata: {totalCount: 50}}),
  '/messages200': JSON.stringify({messages: list(200, message), _metadata: {syncState: ''}}),
  '/chats200': JSON.stringify({conversations: list(200, chat), _metadata: {totalCount: 200}}),
};
const packed = Object.fromEntries(Object.entries(bodies).map(([path, body]) => [path, zlib.gzipSync(body)]));

let connections = 0, open = 0, most = 0, requests = 0, count = 0;
const server = http.createServer((request, response) => {
  const url = new URL(request.url, 'http://x');
  if (url.pathname === '/stats') {
    response.end(JSON.stringify({connections, most, requests}));
    connections = most = requests = count = 0;
    return;
  }
  requests++; open++; most = Math.max(most, open);
  let ms = Number(url.searchParams.get('ms') || 0);
  const slow = Number(url.searchParams.get('slow') || 0);
  if (slow && count++ % slow === 0) ms *= 4;
  const answer = () => {
    open--;
    const zip = /gzip/.test(request.headers['accept-encoding'] || '');
    const body = zip ? packed[url.pathname] : Buffer.from(bodies[url.pathname] || '{}');
    response.writeHead(200, {'Content-Type': 'application/json', 'Content-Length': body.length, ...(zip ? {'Content-Encoding': 'gzip'} : {})});
    response.end(body);
  };
  // The shortest timer takes 15 ms on Windows.
  if (ms) setTimeout(answer, ms); else answer();
});
server.keepAliveTimeout = 60000;
server.on('connection', (socket) => { connections++; socket.setNoDelay(true); });
server.listen(Number(process.argv[2]), '127.0.0.1', () => console.log('listening', Object.entries(bodies).map(([p, b]) => `${p} ${Buffer.byteLength(b)} (${packed[p].length} packed)`).join(', ')));
