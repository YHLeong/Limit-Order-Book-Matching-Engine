"""Run lob_feed and stream its book to browsers. Env: LOB_FEED, LOB_RATE."""
import asyncio
import json
import os
import subprocess
import threading
from collections import deque
from contextlib import asynccontextmanager
from pathlib import Path

from fastapi import FastAPI, WebSocket, WebSocketDisconnect
from fastapi.responses import HTMLResponse

ROOT = Path(__file__).resolve().parent.parent
FEED = os.environ.get("LOB_FEED") or str(
    ROOT / "build" / ("lob_feed.exe" if os.name == "nt" else "lob_feed"))
RATE = os.environ.get("LOB_RATE", "500")
DEPTH = 10


class BookState:
    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.sides: dict[str, dict[int, tuple[int, int]]] = {"B": {}, "S": {}}
        self.trades: deque = deque(maxlen=20)
        self.seq = self.dropped = self.gaps = 0
        self.alive = False

    def apply(self, m: dict) -> None:
        with self.lock:
            if m["t"] == "snap":  # authoritative: repairs anything lost to drops
                self.sides["B"] = {p: (q, n) for p, q, n in m["bids"]}
                self.sides["S"] = {p: (q, n) for p, q, n in m["asks"]}
                self.seq, self.dropped = m["seq"], m["dropped"]
                return
            if self.seq and m["seq"] != self.seq + 1:
                self.gaps += 1
            self.seq = m["seq"]
            if m["t"] == "trade":
                self.trades.appendleft((m["px"], m["qty"], m["side"]))
            elif m["qty"]:
                self.sides[m["side"]][m["px"]] = (m["qty"], m["n"])
            else:
                self.sides[m["side"]].pop(m["px"], None)

    def view(self) -> dict:
        def top(side: str, reverse: bool) -> list:
            return [(p, *v) for p, v in sorted(self.sides[side].items(), reverse=reverse)[:DEPTH]]

        with self.lock:
            return {"bids": top("B", True), "asks": top("S", False), "trades": list(self.trades),
                    "seq": self.seq, "dropped": self.dropped, "gaps": self.gaps,
                    "alive": self.alive}


state = BookState()


def read_feed(proc: subprocess.Popen) -> None:
    for line in proc.stdout:
        state.apply(json.loads(line))
    state.alive = False


@asynccontextmanager
async def lifespan(_: FastAPI):
    proc = subprocess.Popen([FEED, RATE], stdout=subprocess.PIPE, text=True)
    state.alive = True
    reader = threading.Thread(target=read_feed, args=(proc,), daemon=True)
    reader.start()
    try:
        yield
    finally:
        proc.terminate()
        proc.wait(timeout=5)
        reader.join(timeout=5)


app = FastAPI(lifespan=lifespan)

PAGE = """<!doctype html><meta charset="utf-8"><title>lob-engine</title>
<style>
:root{color-scheme:light dark}body{font:14px ui-monospace,Consolas,monospace;margin:24px}
main{display:flex;gap:48px;flex-wrap:wrap}td,th{padding:2px 10px;text-align:right}
.B{color:#1a9850}.S{color:#d73027}
</style>
<h3>lob-engine</h3><p id="status">connecting</p>
<main><table><thead><tr><th>price<th>qty<th>orders</thead><tbody id="book"></tbody></table>
<table><thead><tr><th>trade px<th>qty<th>side</thead><tbody id="trades"></tbody></table></main>
<script>
const $ = id => document.getElementById(id);
const rows = (el, data) => el.replaceChildren(...data.map(([cls, cells]) => {
  const tr = document.createElement("tr"); tr.className = cls;
  for (const c of cells) tr.insertCell().textContent = c;
  return tr;
}));
const ws = new WebSocket(`${location.protocol === "https:" ? "wss" : "ws"}://${location.host}/ws`);
ws.onmessage = ({data}) => {
  const s = JSON.parse(data);
  rows($("book"), [...s.asks.slice().reverse().map(l => ["S", l]), ...s.bids.map(l => ["B", l])]);
  rows($("trades"), s.trades.map(t => [t[2], t]));
  $("status").textContent =
    `feed ${s.alive ? "live" : "stopped"} | seq ${s.seq} | dropped ${s.dropped} | gaps ${s.gaps}`;
};
ws.onclose = () => $("status").textContent = "disconnected";
</script>"""


@app.get("/")
def index() -> HTMLResponse:
    return HTMLResponse(PAGE)


@app.websocket("/ws")
async def stream(ws: WebSocket) -> None:
    await ws.accept()
    try:
        while True:  # conflated 10 Hz: a slow client never backs up the feed
            await ws.send_json(state.view())
            await asyncio.sleep(0.1)
    except WebSocketDisconnect:
        pass
