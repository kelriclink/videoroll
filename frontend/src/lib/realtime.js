import { orchestratorWebSocketUrl } from "./urls.js";
import { listen, notify } from "./listeners.js";

const delays = [1000, 2000, 5000, 10_000, 30_000];
const sharedTopics = new Set(["tasks", "queue", "resources", "agents", "publishing"]);
const taskTopic = /^task:[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/;

/** A single cookie-authenticated socket per client, opened lazily by subscribe(). */
export function createRealtime({ openSocket = () => new WebSocket(orchestratorWebSocketUrl()) } = {}) {
  const subscriptions = new Set();
  const statusListeners = new Set();
  let status = "idle";
  let closeCode;
  let socket = null;
  let retryTimer;
  let staleTimer;
  let attempt = 0;
  let hasConnected = false;
  let lastSent;

  function setStatus(next, code) {
    if (status === next && code === closeCode) return;
    status = next;
    closeCode = code;
    for (const { listener } of statusListeners) notify(listener, next, code);
  }

  function onStatus(listener, { signal } = {}) {
    const off = listen(statusListeners, { listener }, signal);
    if (!signal?.aborted) notify(listener, status, closeCode);
    return off;
  }

  function allTopics() {
    const topics = new Set();
    for (const sub of subscriptions) for (const topic of sub.topics) topics.add(topic);
    return topics;
  }

  function sendSubscriptions() {
    if (status !== "connected" || socket?.readyState !== 1) return;
    const frame = JSON.stringify({ op: "set_subscriptions", topics: [...allTopics()].sort() });
    if (frame === lastSent) return;
    socket.send(frame);
    lastSent = frame;
  }

  function dispatch(topics, event) {
    for (const sub of [...subscriptions]) {
      if (!subscriptions.has(sub) || (topics && !topics.some((topic) => sub.topics.has(topic)))) continue;
      if (event) notify(sub.onEvent, event);
      else notify(sub.onResync);
    }
  }

  function resetSocket() {
    clearTimeout(retryTimer);
    clearTimeout(staleTimer);
    const current = socket;
    socket = null;
    lastSent = undefined;
    return current;
  }

  function disconnected(code) {
    resetSocket();
    if (!subscriptions.size) return;
    // Rejects need user intervention, not an endless auth or reload loop.
    if (code === 4401 || code === 4403) {
      setStatus("offline", code);
      return;
    }
    const wait = delays[Math.min(attempt++, delays.length - 1)];
    retryTimer = setTimeout(connect, wait);
    setStatus("reconnecting", code);
  }

  function armWatchdog(current) {
    clearTimeout(staleTimer);
    staleTimer = setTimeout(() => {
      if (current !== socket) return;
      disconnected(4000);
      current.close(4000, "heartbeat timeout");
    }, 45_000);
  }

  function connect() {
    if (!subscriptions.size || socket) return;
    try { socket = openSocket(); } catch { disconnected(); return; }
    const current = socket;
    armWatchdog(current);
    current.onmessage = ({ data }) => {
      if (current !== socket) return;
      let frame;
      try { frame = JSON.parse(data); } catch { return; }
      if (!frame || typeof frame.type !== "string") return;
      armWatchdog(current);
      if (frame.type === "ready" && status !== "connected") {
        const resync = hasConnected;
        hasConnected = true;
        attempt = 0;
        setStatus("connected");
        sendSubscriptions();
        // Older servers don't send resync_required after re-subscribing.
        if (resync && socket === current) dispatch();
      } else if (frame.type === "heartbeat" && current.readyState === 1) {
        current.send(JSON.stringify({ op: "pong" }));
      } else if (frame.type === "resync_required") {
        dispatch(Array.isArray(frame.topics) ? frame.topics : undefined);
      } else if (frame.type === "event" && Array.isArray(frame.topics) && typeof frame.name === "string") {
        dispatch(frame.topics, frame);
      }
    };
    current.onerror = () => { if (current === socket) current.close(); };
    current.onclose = ({ code }) => { if (current === socket) disconnected(code); };
    setStatus(hasConnected || attempt ? "reconnecting" : "connecting");
  }

  function onRemove() {
    if (subscriptions.size) return sendSubscriptions();
    resetSocket()?.close(1000, "no subscriptions");
    hasConnected = false;
    attempt = 0;
    setStatus("idle");
  }

  function subscribe(topics, onEvent, onResync, { signal } = {}) {
    if (signal?.aborted || topics.length === 0) return () => {};
    // The server rejects the entire set if any topic is invalid or over limit.
    const selected = new Set(topics.map((name) => name.trim().toLowerCase()));
    const combined = allTopics();
    for (const name of selected) {
      if (!sharedTopics.has(name) && !taskTopic.test(name)) throw new TypeError(`无效实时主题：${name}`);
      combined.add(name);
    }
    if (combined.size > 32) throw new RangeError("实时订阅主题不能超过 32 个");
    const off = listen(subscriptions, { topics: selected, onEvent, onResync }, signal, onRemove);
    if (subscriptions.size === 1) connect();
    else sendSubscriptions();
    return off;
  }

  function reconnect() {
    if (!subscriptions.size) return;
    resetSocket()?.close(1000, "reconnect");
    attempt = 0;
    connect();
  }

  return { subscribe, onStatus, reconnect, get status() { return status; } };
}

export const realtime = createRealtime();
