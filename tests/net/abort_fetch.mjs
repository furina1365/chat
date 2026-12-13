import { channel } from 'node:diagnostics_channel';
import { once } from 'node:events';
import { createInterface } from 'node:readline';

const commands = createInterface({input: process.stdin});
const request = once(commands, 'line');
let clientPort;
channel('undici:client:connected').subscribe(({socket}) => { clientPort = socket.localPort; });
console.log('started');
const {url, cookie, body, marker} = JSON.parse((await request)[0]);
const go = once(commands, 'line');
const controller = new AbortController();
console.error('waiting for response headers');
const response = await fetch(url, {
  method: 'POST', body: JSON.stringify(body), signal: controller.signal,
  headers: {'Content-Type': 'application/json', 'X-Chat-Request': '1', Cookie: cookie},
});
if (!response.ok) throw new Error(`chat returned HTTP ${response.status}`);
console.error(`HTTP ${response.status}, waiting for SSE marker`);
const reader = response.body.getReader();
const decoder = new TextDecoder();
let text = '';
while (!text.includes(marker)) {
  const {done, value} = await reader.read();
  if (done) throw new Error('SSE ended before the expected frame');
  text += decoder.decode(value, {stream: true});
}
if (!clientPort) throw new Error('fetch did not report its local socket port');
console.log(`ready ${clientPort}`);
if ((await go)[0] !== 'abort') throw new Error('expected abort command');
controller.abort();
try {
  await reader.read();
  throw new Error('fetch was not aborted');
} catch (error) {
  if (error.name !== 'AbortError') throw error;
}
process.stdin.destroy();
