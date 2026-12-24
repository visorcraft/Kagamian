// kagamian — OpenCode v2 & v1 plugin.
//
// Maintains a single persistent TCP JSON-lines connection with a bounded,
// coalescing FIFO queue to kagamian.local:5555 (override host with
// FACE_HOST, port with FACE_PORT, optional auth token with FACE_TOKEN).
// When KAGAMIAN_MIND=1 is set, optionally mirrors lightweight subagent/tool
// activity into Glass Mind / Swarm Terrarium via POST /api/mind (port
// FACE_HTTP_PORT, default 80).
// Always fails silently if the board is offline so OpenCode is never blocked.

import http from "node:http";
import net from "node:net";

const DEFAULT_HOST = process.env.FACE_HOST || "kagamian.local";
const DEFAULT_PORT = Number(process.env.FACE_PORT || 5555);
const DEFAULT_HTTP_PORT = Number(process.env.FACE_HTTP_PORT || 80);
const DEFAULT_TOKEN = process.env.FACE_TOKEN || "";
const MAX_QUEUE = 16;
const MAX_MIND_NODES = 12;
const DEFAULT_MIND_MAX_RETRIES = 3;
const DEFAULT_MIND_RETRY_BASE_MS = 250;
const DEFAULT_MIND_RETRY_MAX_MS = 4000;
const DEFAULT_MIND_TIMEOUT_MS = 1500;

export function createFaceConnection(host, port, token) {
  let currentSock = null;
  let connecting = false;
  let rxBuf = "";
  let nextId = 1;
  let pendingReq = null; // { id, resolve, timer }
  let reconnectTimer = null;
  const queue = []; // { cmd, coalescable, resolve }

  function settlePending(ok) {
    if (!pendingReq) return;
    clearTimeout(pendingReq.timer);
    const r = pendingReq.resolve;
    pendingReq = null;
    r(ok);
  }

  function scheduleReconnect() {
    if (reconnectTimer || queue.length === 0) return;
    reconnectTimer = setTimeout(() => {
      reconnectTimer = null;
      ensureConnected();
    }, 1500);
    if (reconnectTimer.unref) reconnectTimer.unref();
  }

  function teardown(targetSock) {
    if (targetSock && currentSock !== targetSock) return;
    connecting = false;
    const prev = currentSock;
    currentSock = null;
    rxBuf = "";
    if (prev) {
      prev.destroy();
    }
    settlePending(false);
    scheduleReconnect();
  }

  function pump() {
    if (!currentSock || currentSock.destroyed || connecting || pendingReq || queue.length === 0) return;
    const item = queue.shift();
    const id = nextId++;
    const payload = Object.assign({ id }, item.cmd);
    if (token && !payload.token) payload.token = token;
    const activeSock = currentSock;
    const timer = setTimeout(() => {
      if (currentSock !== activeSock) return;
      settlePending(false);
      teardown(activeSock);
    }, 1800);
    if (timer.unref) timer.unref();
    pendingReq = { id, resolve: item.resolve, timer };
    try {
      activeSock.write(JSON.stringify(payload) + "\n");
    } catch {
      teardown(activeSock);
    }
  }

  function ensureConnected() {
    if (currentSock || connecting) return;
    connecting = true;
    try {
      const sock = net.createConnection({ host, port });
      currentSock = sock;
      rxBuf = "";
      sock.setTimeout(5000);
      sock.on("connect", () => {
        if (sock !== currentSock) return;
        connecting = false;
        sock.setTimeout(0);
        pump();
      });
      sock.on("data", (chunk) => {
        if (sock !== currentSock) return;
        rxBuf += chunk.toString("utf8");
        let nl;
        while ((nl = rxBuf.indexOf("\n")) !== -1) {
          const line = rxBuf.slice(0, nl).trim();
          rxBuf = rxBuf.slice(nl + 1);
          if (!line) continue;
          let obj;
          try {
            obj = JSON.parse(line);
          } catch {
            continue;
          }
          // Ignore unsolicited touch/media events (F47).
          if (obj && typeof obj === "object" && "event" in obj && obj.id === undefined) {
            continue;
          }
          if (pendingReq && obj && obj.id === pendingReq.id) {
            settlePending(Boolean(obj.ok));
            pump();
          }
        }
      });
      sock.on("timeout", () => {
        if (sock !== currentSock) return;
        teardown(sock);
      });
      sock.on("error", () => {
        if (sock !== currentSock) return;
        teardown(sock);
      });
      sock.on("close", () => {
        // I-7: ignore stale socket close so an old socket never settles a newer socket's pendingReq.
        if (sock !== currentSock) return;
        currentSock = null;
        connecting = false;
        rxBuf = "";
        settlePending(false);
        scheduleReconnect();
      });
    } catch {
      currentSock = null;
      connecting = false;
      rxBuf = "";
      scheduleReconnect();
    }
  }

  function enqueue(cmd, coalescable = false) {
    return new Promise((resolve) => {
      if (coalescable && cmd.cmd) {
        const idx = queue.findIndex((q) => q.coalescable && q.cmd.cmd === cmd.cmd);
        if (idx !== -1) {
          queue[idx].resolve(false);
          queue.splice(idx, 1);
        }
      }
      if (queue.length >= MAX_QUEUE) {
        const drop = queue.shift();
        if (drop) drop.resolve(false);
      }
      queue.push({ cmd, coalescable, resolve });
      ensureConnected();
      pump();
    });
  }

  function close() {
    if (reconnectTimer) {
      clearTimeout(reconnectTimer);
      reconnectTimer = null;
    }
    while (queue.length > 0) {
      const drop = queue.shift();
      if (drop) drop.resolve(false);
    }
    connecting = false;
    rxBuf = "";
    const prev = currentSock;
    currentSock = null;
    settlePending(false);
    if (prev) {
      prev.destroy();
    }
  }

  return { send: enqueue, close };
}

function truncateUtf8(str, maxBytes) {
  const s = String(str ?? "");
  const buf = Buffer.from(s, "utf8");
  if (buf.length <= maxBytes) return s;
  let end = maxBytes;
  while (end > 0 && (buf[end] & 0xc0) === 0x80) end -= 1;
  return buf.subarray(0, end).toString("utf8");
}

function sanitizeNodeId(raw, fallback = "node") {
  const cleaned = String(raw || "")
    .toLowerCase()
    .replace(/[^a-z0-9_-]+/g, "_")
    .replace(/^_+|_+$/g, "");
  return truncateUtf8(cleaned || fallback, 31);
}

function isAgentToolName(toolName) {
  const s = String(toolName || "").toLowerCase();
  return (
    s === "task" ||
    s === "agent" ||
    s === "subagent" ||
    s === "swarm" ||
    s.includes("subagent") ||
    s.includes("agent") ||
    s.includes("swarm")
  );
}

export function createMindMirror(host, httpPort, token, debounceMs = 120, options = {}) {
  const baseDebounceMs = Math.max(0, Number(debounceMs) || 0);
  const maxRetries = Math.max(
    0,
    Math.floor(Number(options?.maxRetries ?? DEFAULT_MIND_MAX_RETRIES)),
  );
  const retryBaseMs = Math.max(1, Number(options?.retryBaseMs ?? DEFAULT_MIND_RETRY_BASE_MS));
  const retryMaxMs = Math.max(
    retryBaseMs,
    Number(options?.retryMaxMs ?? DEFAULT_MIND_RETRY_MAX_MS),
  );
  const requestTimeoutMs = Math.max(50, Number(options?.timeoutMs ?? DEFAULT_MIND_TIMEOUT_MS));

  const nodes = new Map();
  const order = [];
  let pendingPackets = [];
  let flushTimer = null;
  let activeReq = null;
  let dirtySeq = 0;
  let sentSeq = 0;
  let ackedSeq = 0;
  let retryCount = 0;
  let closed = false;
  let title = "OpenCode";

  function upsertNode(id, patch) {
    const key = sanitizeNodeId(id, "node");
    const prev = nodes.get(key) || {
      id: key,
      label: truncateUtf8(patch.label || key, 47),
      kind: "idea",
      state: "active",
    };
    const next = Object.assign({}, prev, patch, { id: key });
    if (next.label !== undefined) next.label = truncateUtf8(next.label, 47);
    if (next.subtitle !== undefined) next.subtitle = truncateUtf8(next.subtitle, 47);
    if (next.kind !== undefined) next.kind = truncateUtf8(next.kind, 15);
    if (next.state !== undefined) next.state = truncateUtf8(next.state, 15);
    nodes.set(key, next);
    const idx = order.indexOf(key);
    if (idx !== -1) order.splice(idx, 1);
    order.push(key);

    // Keep graph bounded to MAX_MIND_NODES, never evicting the root opencode node.
    while (order.length > MAX_MIND_NODES) {
      const evictIdx = order.findIndex((k) => k !== "opencode" && nodes.get(k)?.state === "done");
      const targetIdx = evictIdx !== -1 ? evictIdx : order.findIndex((k) => k !== "opencode");
      if (targetIdx === -1) break;
      const [evicted] = order.splice(targetIdx, 1);
      nodes.delete(evicted);
    }
    return key;
  }

  upsertNode("opencode", { label: "OpenCode", kind: "agent", state: "active", subtitle: "ready" });

  function backoffDelayMs(attempt) {
    const exp = Math.max(0, attempt - 1);
    return Math.min(retryMaxMs, retryBaseMs * (2 ** Math.min(exp, 20)));
  }

  function buildPayload() {
    const nodeList = Array.from(nodes.values());
    const hasSubagents = nodeList.some((n) => n.id !== "opencode" && n.kind === "agent");
    const edges = [];
    for (const n of nodeList) {
      if (n.id === "opencode") continue;
      edges.push({
        from: "opencode",
        to: n.id,
        kind: n.kind === "agent" ? "packet" : "explore",
      });
    }
    const sentPackets = pendingPackets.slice(-12);
    pendingPackets = [];
    return {
      payload: {
        mode: hasSubagents ? "swarm" : "mind",
        title: truncateUtf8(title, 63),
        patch: false,
        nodes: nodeList,
        edges,
        packets: sentPackets,
      },
      sentPackets,
    };
  }

  function scheduleFlush(delayMs = baseDebounceMs) {
    if (closed || activeReq || flushTimer) return;
    const waitMs = Math.max(0, Number(delayMs) || 0);
    flushTimer = setTimeout(() => {
      flushTimer = null;
      flushNow();
    }, waitMs);
    if (flushTimer.unref) flushTimer.unref();
  }

  function markDirty() {
    if (closed) return;
    dirtySeq += 1;
    if (!activeReq && !flushTimer && retryCount > maxRetries) {
      retryCount = 0;
    }
    const delay = retryCount > 0 ? backoffDelayMs(retryCount) : baseDebounceMs;
    scheduleFlush(delay);
  }

  function flushNow() {
    if (closed || activeReq) return;
    if (dirtySeq <= ackedSeq) return;

    const reqSeq = dirtySeq;
    sentSeq = reqSeq;
    const { payload, sentPackets } = buildPayload();
    const body = Buffer.from(JSON.stringify(payload), "utf8");
    const headers = {
      "Content-Type": "application/json",
      "Content-Length": String(body.length),
    };
    if (token) {
      headers.Authorization = `Bearer ${token}`;
    }

    let req = null;
    let settled = false;
    let gotResponse = false;

    function finish(outcome) {
      if (settled) return;
      settled = true;
      if (req && activeReq === req) activeReq = null;
      if (closed) return;

      if (outcome === "ok" || outcome === "non_retryable") {
        ackedSeq = Math.max(ackedSeq, reqSeq);
        retryCount = 0;
        if (dirtySeq > ackedSeq) {
          scheduleFlush(baseDebounceMs);
        }
        return;
      }

      // Transient network/timeout/5xx error (R2-M28-L3):
      // Preserve mid-flight mutations (dirtySeq > sentSeq) and retry with
      // bounded exponential backoff so offline boards never spin infinitely.
      const hasNewerMutation = dirtySeq > sentSeq;
      retryCount += 1;
      if (retryCount <= maxRetries) {
        // Replay bounded transient packets on retry so short blips keep animations.
        if (sentPackets.length > 0) {
          pendingPackets = sentPackets.concat(pendingPackets).slice(-12);
        }
        scheduleFlush(backoffDelayMs(retryCount));
      } else if (hasNewerMutation) {
        // Retry budget for the earlier snapshot was exhausted, but a newer
        // mutation arrived mid-flight; give the latest snapshot one capped
        // delivery attempt without spinning infinitely if it also fails.
        scheduleFlush(retryMaxMs);
      } else {
        // Retries exhausted with no newer mutations: go idle and discard stale
        // failed packets until a fresh mutation arrives.
        pendingPackets = [];
      }
    }

    try {
      req = http.request(
        {
          host,
          port: httpPort,
          path: "/api/mind",
          method: "POST",
          headers,
          timeout: requestTimeoutMs,
        },
        (res) => {
          gotResponse = true;
          const status = res.statusCode || 0;
          let resEnded = false;
          res.resume();
          res.on("end", () => {
            resEnded = true;
            if (status >= 200 && status < 300) {
              finish("ok");
            } else if (status >= 500 || status === 429 || status === 408 || status === 0) {
              finish("error");
            } else {
              finish("non_retryable");
            }
          });
          res.on("error", () => {
            finish("error");
          });
          res.on("close", () => {
            if (!resEnded) {
              finish("error");
            }
          });
        },
      );
      activeReq = req;
      req.on("timeout", () => {
        req.destroy(new Error("request timeout"));
      });
      req.on("error", () => {
        finish("error");
      });
      req.on("close", () => {
        if (!settled && !gotResponse) {
          finish("error");
        }
      });
      req.end(body);
    } catch {
      finish("error");
    }
  }

  function pushPacket(from, to, label, color) {
    const pkt = {
      from: sanitizeNodeId(from, "opencode"),
      to: sanitizeNodeId(to, "node"),
    };
    if (label) pkt.label = truncateUtf8(label, 19);
    if (color) pkt.color = truncateUtf8(color, 15);
    pendingPackets.push(pkt);
    if (pendingPackets.length > 12) pendingPackets.shift();
  }

  return {
    setRootState(state, subtitle) {
      upsertNode("opencode", { label: "OpenCode", kind: "agent", state, subtitle });
      markDirty();
    },
    onToolBefore(input) {
      const rawName = input?.tool || input?.name || input?.call?.name || "tool";
      const label = truncateUtf8(String(rawName), 47);
      const isAgent = isAgentToolName(rawName);
      const subId = input?.callID || input?.id || rawName;
      const nid = upsertNode(isAgent ? `agent_${subId}` : `tool_${rawName}`, {
        label,
        kind: isAgent ? "agent" : "file",
        state: isAgent ? "working" : "active",
        subtitle: truncateUtf8(isAgent ? "running subagent" : "running tool", 47),
      });
      upsertNode("opencode", { label: "OpenCode", kind: "agent", state: "working", subtitle: label });
      pushPacket("opencode", nid, truncateUtf8(label, 19), "#38bdf8");
      markDirty();
    },
    onToolAfter(input, output) {
      const rawName = input?.tool || input?.name || input?.call?.name || "tool";
      const label = truncateUtf8(String(rawName), 47);
      const isAgent = isAgentToolName(rawName);
      const subId = input?.callID || input?.id || rawName;
      const failed = Boolean(output?.error || output?.isError);
      const nid = upsertNode(isAgent ? `agent_${subId}` : `tool_${rawName}`, {
        label,
        kind: isAgent ? "agent" : "file",
        state: failed ? "alert" : "done",
        subtitle: failed ? "error" : "done",
      });
      pushPacket(nid, "opencode", failed ? "err" : "ok", failed ? "#f43f5e" : "#10b981");
      markDirty();
    },
    onSubagentEvent(id, label, state, subtitle) {
      const nid = upsertNode(`agent_${id}`, {
        label: label || id,
        kind: "agent",
        state: state || "working",
        subtitle: subtitle || "",
      });
      pushPacket("opencode", nid, truncateUtf8(state || "sync", 19), "#a78bfa");
      markDirty();
    },
    close() {
      closed = true;
      pendingPackets = [];
      if (flushTimer) {
        clearTimeout(flushTimer);
        flushTimer = null;
      }
      if (activeReq) {
        const req = activeReq;
        activeReq = null;
        try {
          req.destroy();
        } catch {
          // ignore
        }
      }
    },
  };
}

function createHooks(options = {}) {
  const host = options.host || DEFAULT_HOST;
  const port = Number(options.port || DEFAULT_PORT);
  const httpPort = Number(options.httpPort || process.env.FACE_HTTP_PORT || DEFAULT_HTTP_PORT);
  const token = options.token || DEFAULT_TOKEN;
  const mindEnv = process.env.KAGAMIAN_MIND ?? process.env.VISORCRAFT_MIND;
  const mindEnabled =
    options.mind !== undefined
      ? options.mind === true || options.mind === "1" || options.mind === "true"
      : mindEnv === "1" || mindEnv === "true";

  const conn = createFaceConnection(host, port, token);
  const mind = mindEnabled
    ? createMindMirror(host, httpPort, token, options.mindDebounceMs ?? 120)
    : null;

  const send = (obj, coalescable = false) => {
    void conn.send(obj, coalescable);
  };

  let glanceStep = 0;
  const glanceTargets = [
    [-0.25, -0.1],
    [0.25, -0.05],
    [0.0, 0.15],
  ];

  function emitActivity(state, ttlMs = 45000, coalescable = true) {
    send({ cmd: "activity", source: "opencode", state, priority: 50, ttl_ms: ttlMs }, coalescable);
  }

  function handleEvent(event) {
    if (!event || typeof event !== "object") return;
    const type = event.type;
    const props = event.properties || event.data || {};

    if (type === "session.status") {
      const statusType = props?.status?.type || props?.type;
      if (statusType === "busy" || statusType === "retry") {
        emitActivity("thinking", 45000, true);
        if (mind) mind.setRootState("active", statusType);
      } else if (statusType === "idle") {
        emitActivity("success", 4000, false);
        if (mind) mind.setRootState("done", "idle");
      }
      return;
    }

    if (type === "session.idle") {
      emitActivity("success", 4000, false);
      if (mind) mind.setRootState("done", "idle");
      return;
    }

    if (type === "session.error") {
      emitActivity("error", 6000, false);
      if (mind) mind.setRootState("alert", "error");
      return;
    }

    if (type === "permission.asked") {
      emitActivity("waiting", 60000, false);
      if (mind) mind.setRootState("pinned", "waiting approval");
      return;
    }

    if (type === "message.updated") {
      const role = props?.info?.role || props?.role;
      if (role === "assistant") {
        emitActivity("thinking", 45000, true);
        if (mind) mind.setRootState("active", "thinking");
      }
      return;
    }

    if (mind) {
      if (type === "session.created" && (props?.info?.parentID || props?.parentID)) {
        const sid = props?.info?.id || props?.id || "subagent";
        const title = props?.info?.title || props?.title || sid;
        mind.onSubagentEvent(sid, title, "working", "spawned");
      } else if (typeof type === "string" && (type.startsWith("subagent.") || type.startsWith("agent."))) {
        const sid = props?.id || props?.name || props?.agent || "worker";
        const state = type.endsWith("done") || type.endsWith("completed")
          ? "done"
          : type.endsWith("error") || type.endsWith("failed")
            ? "alert"
            : "working";
        mind.onSubagentEvent(sid, props?.title || props?.name || sid, state, props?.task || type);
      }
    }
  }

  return {
    event: async ({ event }) => {
      handleEvent(event);
    },
    "tool.execute.before": async (input) => {
      const [gx, gy] = glanceTargets[glanceStep++ % glanceTargets.length];
      send({ cmd: "look", x: gx, y: gy }, true);
      emitActivity("working", 30000, true);
      if (mind) mind.onToolBefore(input);
    },
    "tool.execute.after": async (input, output) => {
      if (output?.error || output?.isError) {
        emitActivity("warning", 4000, false);
      }
      if (mind) mind.onToolAfter(input, output);
    },
    _close: () => {
      conn.close();
      if (mind) mind.close();
    },
  };
}

// OpenCode v1 server hook contract
export async function FacePlugin(_input = {}, options = {}) {
  return createHooks(options);
}

// OpenCode v2 plugin contract
export async function setupFacePlugin(ctx) {
  const options = ctx?.options || {};
  const hooks = createHooks(options);
  const controller = new AbortController();

  if (ctx?.event?.subscribe) {
    void (async () => {
      try {
        for await (const event of ctx.event.subscribe({ signal: controller.signal })) {
          try {
            await hooks.event({ event });
          } catch {
            // Never interrupt OpenCode
          }
        }
      } catch {
        // Subscription aborted on shutdown
      }
    })();
  }

  if (ctx?.tool?.hook) {
    try {
      await ctx.tool.hook("before", hooks["tool.execute.before"]);
      await ctx.tool.hook("after", hooks["tool.execute.after"]);
    } catch {
      // Optional hook depending on OpenCode minor version
    }
  }

  return () => {
    controller.abort();
    hooks._close();
  };
}

export default {
  id: "kagamian",
  server: FacePlugin,
};
