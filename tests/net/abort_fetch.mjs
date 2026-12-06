import { channel } from 'node:diagnostics_channel';
import { once } from 'node:events';
const [url, cookie, body, marker] = process.argv.slice(2);
const go = once(process.stdin, 'data');
let clientPort;
channel('undici:client:connected').subscribe(({socket}) => { clientPort = socket.localPort; });
const controller = new AbortController();
const response = await fetch(url, {
  method: 'POST', body, signal: controller.signal,
  headers: {'Content-Type': 'application/json', 'X-Chat-Request': '1', Cookie: cookie},
});
if (!response.ok) throw new Error(`chat returned HTTP ${response.status}`);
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
await go;
controller.abort();
try {
  await reader.read();
  throw new Error('fetch was not aborted');
} catch (error) {
  if (error.name !== 'AbortError') throw error;
}
process.stdin.destroy();
