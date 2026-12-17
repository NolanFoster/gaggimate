// SPIKE: the cloud end of the GaggiMate CloudLink (src/display/plugins/CloudLinkPlugin.cpp).
// The machine opens a WebSocket to /device and streams status and heap reports; this relay
// keeps the heap reports so the RAM cost of a permanent TLS link can be judged.
// Not the MCP server: no OAuth here, one shared bearer token for everything. See docs/cloudlink-spike.md.
import { DurableObject } from 'cloudflare:workers';

interface Env {
  MACHINE: DurableObjectNamespace<Machine>;
  DEVICE_TOKEN: string;
}

type Json = Record<string, unknown>;

const MAX_SAMPLES = 5000;
const PING_TIMEOUT_MS = 5000;

async function authorized(request: Request, env: Env): Promise<boolean> {
  if (!env.DEVICE_TOKEN) return false;
  const header = request.headers.get('Authorization') ?? '';
  const expected = `Bearer ${env.DEVICE_TOKEN}`;
  // Hash both sides so the comparison is constant time whatever their lengths.
  const enc = new TextEncoder();
  const [a, b] = await Promise.all([
    crypto.subtle.digest('SHA-256', enc.encode(header)),
    crypto.subtle.digest('SHA-256', enc.encode(expected)),
  ]);
  return crypto.subtle.timingSafeEqual(a, b);
}

export default {
  async fetch(request: Request, env: Env): Promise<Response> {
    const { pathname } = new URL(request.url);
    if (!['/device', '/stats', '/ping', '/heap'].includes(pathname)) {
      return new Response('Not found', { status: 404 });
    }
    if (!(await authorized(request, env))) {
      return new Response('Unauthorized', { status: 401 });
    }
    // Single machine: one Durable Object holds its socket and its history.
    const stub = env.MACHINE.get(env.MACHINE.idFromName('machine'));
    return stub.fetch(request);
  },
} satisfies ExportedHandler<Env>;

export class Machine extends DurableObject<Env> {
  private pending = new Map<string, (reply: Json) => void>();
  private hello: Json | null = null;
  private lastStatus: Json | null = null;
  private statusCount = 0;

  constructor(ctx: DurableObjectState, env: Env) {
    super(ctx, env);
    ctx.storage.sql.exec(
      'CREATE TABLE IF NOT EXISTS samples (id INTEGER PRIMARY KEY AUTOINCREMENT, ts INTEGER NOT NULL, body TEXT NOT NULL)',
    );
    ctx.storage.sql.exec('CREATE TABLE IF NOT EXISTS kv (k TEXT PRIMARY KEY, v TEXT NOT NULL)');
    for (const row of ctx.storage.sql.exec<{ k: string; v: string }>('SELECT k, v FROM kv')) {
      if (row.k === 'hello') this.hello = JSON.parse(row.v);
    }
  }

  async fetch(request: Request): Promise<Response> {
    const { pathname, searchParams } = new URL(request.url);
    switch (pathname) {
      case '/device':
        return this.acceptDevice(request);
      case '/stats':
        return Response.json(this.stats(Number(searchParams.get('n') ?? 50)));
      case '/ping':
        return Response.json(await this.ping());
      case '/heap':
        return Response.json({ sent: this.send({ tp: 'req:heap' }) });
      default:
        return new Response('Not found', { status: 404 });
    }
  }

  private acceptDevice(request: Request): Response {
    if (request.headers.get('Upgrade')?.toLowerCase() !== 'websocket') {
      return new Response('Expected a WebSocket upgrade', { status: 426 });
    }
    // One machine: a new connection replaces any stale one.
    for (const old of this.ctx.getWebSockets()) old.close(1000, 'replaced');
    const [client, server] = Object.values(new WebSocketPair());
    // Hibernation API: the object can sleep between messages instead of being billed while idle.
    this.ctx.acceptWebSocket(server);
    console.log('device connected');
    return new Response(null, { status: 101, webSocket: client });
  }

  async webSocketMessage(_ws: WebSocket, message: string | ArrayBuffer): Promise<void> {
    if (typeof message !== 'string') return;
    let msg: Json;
    try {
      msg = JSON.parse(message);
    } catch {
      return;
    }
    switch (msg.tp) {
      case 'evt:cloudlink:hello':
        this.hello = { ...msg, at: Date.now() };
        this.ctx.storage.sql.exec(
          'INSERT OR REPLACE INTO kv (k, v) VALUES (?, ?)',
          'hello',
          JSON.stringify(this.hello),
        );
        console.log('hello', JSON.stringify(msg));
        break;
      case 'evt:cloudlink:heap':
        this.ctx.storage.sql.exec('INSERT INTO samples (ts, body) VALUES (?, ?)', Date.now(), message);
        this.ctx.storage.sql.exec(
          'DELETE FROM samples WHERE id <= (SELECT MAX(id) FROM samples) - ?',
          MAX_SAMPLES,
        );
        console.log('heap', message);
        break;
      case 'evt:status':
        this.lastStatus = { ...msg, at: Date.now() };
        this.statusCount++;
        break;
      case 'res:ping': {
        const resolve = this.pending.get(String(msg.rid));
        if (resolve) resolve(msg);
        break;
      }
    }
  }

  async webSocketClose(ws: WebSocket, code: number, reason: string): Promise<void> {
    console.log('device disconnected', code, reason);
    ws.close(code, reason);
  }

  async webSocketError(_ws: WebSocket, error: unknown): Promise<void> {
    console.log('device socket error', String(error));
  }

  private send(msg: Json): boolean {
    const socket = this.ctx.getWebSockets()[0];
    if (!socket) return false;
    socket.send(JSON.stringify(msg));
    return true;
  }

  private async ping(): Promise<Json> {
    const rid = crypto.randomUUID();
    const started = Date.now();
    const reply = new Promise<Json | null>((resolve) => {
      this.pending.set(rid, resolve);
      setTimeout(() => resolve(null), PING_TIMEOUT_MS);
    });
    if (!this.send({ tp: 'req:ping', rid })) {
      this.pending.delete(rid);
      return { connected: false };
    }
    const res = await reply;
    this.pending.delete(rid);
    return res ? { connected: true, rttMs: Date.now() - started, deviceUptimeMs: res.up } : { connected: true, timeout: true };
  }

  private stats(n: number): Json {
    const rows = [
      ...this.ctx.storage.sql.exec<{ ts: number; body: string }>(
        'SELECT ts, body FROM samples ORDER BY id DESC LIMIT ?',
        Math.max(1, Math.min(n, MAX_SAMPLES)),
      ),
    ].map((r) => ({ at: new Date(r.ts).toISOString(), ...JSON.parse(r.body) }));
    const all = [...this.ctx.storage.sql.exec<{ body: string }>('SELECT body FROM samples')].map((r) =>
      JSON.parse(r.body),
    );
    return {
      connected: this.ctx.getWebSockets().length > 0,
      hello: this.hello,
      lastStatus: this.lastStatus,
      statusFramesSinceWake: this.statusCount,
      summary: summarize(all),
      recent: rows,
    };
  }
}

// Per phase (nowifi / wifi / connected): the numbers that decide whether the link fits.
function summarize(samples: Json[]): Json {
  const byPhase: Record<string, Json[]> = {};
  for (const s of samples) (byPhase[String(s.phase)] ??= []).push(s);
  const num = (s: Json, k: string) => Number(s[k] ?? 0);
  const out: Json = { samples: samples.length };
  for (const [phase, list] of Object.entries(byPhase)) {
    const vals = (k: string) => list.map((s) => num(s, k));
    const avg = (k: string) => Math.round(vals(k).reduce((a, b) => a + b, 0) / list.length);
    out[phase] = {
      samples: list.length,
      internalFreeMin: Math.min(...vals('if')),
      internalFreeAvg: avg('if'),
      internalLargestMin: Math.min(...vals('il')),
      internalLowestSinceBoot: Math.min(...vals('im')),
      tlsInternalAvg: avg('tlsI'),
      tlsInternalPeakMax: Math.max(...vals('tlsIPeak')),
      tlsPsramAvg: avg('tlsP'),
      taskStackFreeMin: Math.min(...vals('stackFree')),
      loopGapMaxMs: Math.max(...vals('loopGapMax')),
      sendMaxMs: Math.max(...vals('sendMax')),
      controllerTaskUnhealthy: list.filter((s) => s.ctlHealthy === false).length,
    };
  }
  const last = samples[samples.length - 1];
  if (last) {
    out.connects = last.conn;
    out.failedConnects = last.connFail;
    out.disconnects = last.disc;
    out.drops = last.drops;
    out.lastHandshakeMs = last.hsMs;
  }
  return out;
}
