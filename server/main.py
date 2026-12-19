"""
Render server for the button -> camera -> vision -> haptic proof of concept.

Flow
  0. Camera board  WS   /camera/ws   -> stays connected; server pushes jobs down it
     Button board  WS   /button/ws   -> stays connected; results are pushed down it
  1. Button board  sends {"event":"press"} -> server creates the single active job, answers
                   accepted / busy / camera_offline, and sends {"cmd":"capture",...} to the camera
                   (POST /button still works as a fallback)
  2. Camera board  sends each of its best 4 photos over the same WebSocket as a binary
                   message: [1 byte rank][10 bytes job id][JPEG]. Each photo is sent to the
                   vision model the moment it arrives, so all 4 are read at the same time.
  3. Camera board  sends {"event":"submit","job_id":...,"count":N} when it's done sending.
  4. The answer is decided as soon as 3 reads agree (no waiting for the 4th), or as soon
     as 3-way agreement has become impossible (retake).
  5. The result is pushed to the button board as {"event":"result",...} and the job closes.
     (If the button isn't connected, GET /job/{id} returns it and closes the job instead.)

Saved pages ("hold to save"):
  - A press with "mode":"save" photographs a page (same camera burst). The sharpest photo is
    transcribed once (text + a short description of any pictures) and kept in memory.
  - While any page is saved, every question is answered with those pages as context, and the
    result carries "display": true and a supporting "quote" for the button board's screen
    (those answers are shown on the screen, not buzzed).
  - {"event":"clear"} (or POST /pages/clear) forgets them; they also expire after PAGE_TTL_MIN.

The older HTTP upload endpoints (/camera/{id}/image|submit|fail) still work.
Only one job exists at a time. Run with ONE worker: state is in memory.
"""
import asyncio
import unicodedata
import base64
import json
import logging
import os
import re
import time
import uuid
from collections import Counter

from anthropic import AsyncAnthropic
from fastapi import FastAPI, Header, HTTPException, Request, WebSocket, WebSocketDisconnect
from fastapi.responses import HTMLResponse, Response
import hmac
import html as html_lib

logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
log = logging.getLogger("mcq")

# ---------------------------------------------------------------- config
DEVICE_KEY = os.environ.get("DEVICE_KEY", "")
# Smartest model available (Dec 2026): Claude Fable 5.2. Set CLAUDE_MODEL in Render to override.
MODEL = os.environ.get("CLAUDE_MODEL", "claude-fable-5-2")
# If the main model declines to answer (stop_reason "refusal"), that photo is re-read with this one.
# Set FALLBACK_MODEL to an empty value to turn this off.
FALLBACK_MODEL = os.environ.get("FALLBACK_MODEL", "claude-opus-5-5").strip()
# Newer models think before answering, and that thinking counts toward max_tokens. Leave plenty
# of room (you're only billed for what's used) so the answer letter is never cut off.
MAX_TOKENS = int(os.environ.get("MAX_TOKENS", "4000"))
# How much the model thinks before answering: low (fastest), medium, high (most careful, slowest).
# Medium is a balance for hard or blurry photos. Set AI_EFFORT in Render to change it; an empty
# value uses the model's own default.
EFFORT = os.environ.get("AI_EFFORT", "medium").strip()
JOB_TIMEOUT_S = float(os.environ.get("JOB_TIMEOUT_S", "90"))      # whole job, press -> result
RESULT_HOLD_S = float(os.environ.get("RESULT_HOLD_S", "120"))     # uncollected result auto-closes
REQUIRED_AGREEMENT = 3
IMAGES_EXPECTED = 4
MAX_IMAGE_BYTES = 3_000_000
VALID = "ABCDEFGH"
WS_HEADER = 11  # binary image message: 1 byte rank + 10 byte job id
PAGE_TTL_MIN = float(os.environ.get("PAGE_TTL_MIN", "15"))   # saved pages expire after this idle time
MAX_PAGES = int(os.environ.get("MAX_PAGES", "10"))            # oldest page is dropped past this
TRANSCRIBE_MAX_TOKENS = max(MAX_TOKENS, 8000)                 # room for thinking + a full page of text

PROMPT = """This photo shows one or more multiple-choice questions on paper or a screen.

The camera is hand-held, so the photo may be rotated by any angle (tilted, 45 degrees, sideways
or upside down). A rotated photo is not a reason to answer UNCLEAR. Work out which way the text
reads, and treat the page as upright. "Top" below means the top of the page as the text reads.

1. Find every multiple-choice question whose text and options are visible.
2. Choose ONE question:
   - If a finger or fingertip, or a pencil of any kind (wooden, mechanical, colored) or a pen,
     is clearly visible pointing at the page, choose the question it is pointing at
     (the question in the direction the tip points, nearest to the tip). For a pencil or pen
     the tip is the writing point, not the eraser or cap end.
   - If no finger, pencil or pen is clearly identifiable, choose the question closest to the
     TOP of the page.
3. Read that question and its answer choices, and determine the ONE correct answer choice.
4. Report it as a letter by its POSITION in the list of answer choices: first choice = A,
   second = B, third = C, and so on, even if the choices are labeled 1/2/3/4, a/b/c/d,
   F/G/H/J, or not labeled at all.
   Letters that appear inside the question, a diagram or the math (such as points, corners,
   sides, angles or variables like A, B, x) are NOT answer choices. Only the position of the
   correct answer choice matters.
5. If the chosen question or its options are too blurry, cut off, or obscured to read
   with confidence, answer UNCLEAR. Do not guess.

"""
REPLY_SINGLE = """Reply with exactly one line and nothing else:
ANSWER: <letter>
for example "ANSWER: C", or "ANSWER: UNCLEAR"."""
PROMPT_BODY = PROMPT
PROMPT = PROMPT_BODY + REPLY_SINGLE   # used when no pages are saved (unchanged from before)

# Used when pages are saved: the transcribed pages go first, then the same instructions.
CONTEXT_INTRO = """Earlier, these pages were photographed and transcribed from the book or document
that the questions are about. The question in this photo may be about them: use them, together
with the question's own text, to work out the answer.

"""
CONTEXT_OUTRO = """
"""
REPLY_WITH_QUOTE = """Reply with exactly two lines and nothing else:
ANSWER: <letter>
QUOTE: <the one short sentence from the saved pages (or the question) that best supports the answer>
for example:
ANSWER: C
QUOTE: George climbed up the tall ladder to reach the paint.
If the answer is UNCLEAR, write "QUOTE: none"."""

TRANSCRIBE_PROMPT = """This photo shows a page of a book or document. The camera is hand-held, so the
photo may be rotated by any angle; work out which way the text reads.

Transcribe ALL of the text on the page exactly, in reading order. Then add a line "PICTURES:"
and briefly describe any pictures or illustrations: who is in them, what they are doing, and
where. Write nothing else.

If there is no readable page in the photo, or it is too blurry to read, reply with only the
word UNREADABLE."""
FINAL_RE = re.compile(r"ANSWER\s*[:=\-]?\s*(UNCLEAR|[A-H])\b", re.IGNORECASE)
BARE_RE = re.compile(r"^\(?([A-H])\)?\.?$")
QUOTE_RE = re.compile(r"QUOTE\s*[:=\-]\s*(.+)", re.IGNORECASE)


def build_prompt(context: str | None) -> str:
    if not context:
        return PROMPT
    return CONTEXT_INTRO + context + CONTEXT_OUTRO + "\n" + PROMPT_BODY + REPLY_WITH_QUOTE


def to_ascii(text: str) -> str:
    """The button board's screen font is plain ASCII: swap curly quotes/dashes, drop the rest."""
    for a, b in (("\u2018", "'"), ("\u2019", "'"), ("\u201c", '"'), ("\u201d", '"'),
                 ("\u2013", "-"), ("\u2014", "-"), ("\u2026", "...")):
        text = text.replace(a, b)
    return unicodedata.normalize("NFKD", text).encode("ascii", "ignore").decode()


def parse_quote(text: str) -> str:
    hits = QUOTE_RE.findall(text)
    if not hits:
        return ""
    q = to_ascii(hits[-1]).strip().strip('"').strip()
    return "" if q.lower() in ("none", "n/a", "") else q[:240]


def parse_answer(text: str) -> str:
    """Reads the final 'ANSWER: X' line. Returns one letter 'A'..'H' or 'UNCLEAR'.
    If there's no ANSWER line, only a reply that is nothing but a single letter counts;
    letters inside any other text (e.g. the model's working) are never used as the answer."""
    hits = FINAL_RE.findall(text)
    if hits:
        return hits[-1].upper()          # the last ANSWER line wins
    m = BARE_RE.match(text.strip().upper())
    return m.group(1) if m else "UNCLEAR"

client = AsyncAnthropic()  # reads ANTHROPIC_API_KEY
app = FastAPI()
lock = asyncio.Lock()
job: dict | None = None             # the single active job
camera_ws: WebSocket | None = None  # the camera board's live connection
button_ws: WebSocket | None = None  # the button board's live connection (results are pushed down it)
_bg: set = set()                    # keep references to small background tasks
# The most recent job's photos and AI replies, for the /debug page (kept in memory only)
last_debug: dict = {"job_id": None, "created": None, "images": {}, "replies": {}, "result": None,
                    "mode": None}
saved_pages: list = []   # [{"text", "saved_at", "last_used", "job_id"}], oldest first


def _prune_pages() -> None:
    """Drop all saved pages once they've gone unused for PAGE_TTL_MIN."""
    if saved_pages and time.time() - max(p["last_used"] for p in saved_pages) > PAGE_TTL_MIN * 60:
        log.info("saved pages expired (%d)", len(saved_pages))
        saved_pages.clear()


def _pages_context() -> str | None:
    _prune_pages()
    if not saved_pages:
        return None
    now = time.time()
    for p in saved_pages:
        p["last_used"] = now
    return "\n\n".join(f"=== SAVED PAGE {i} ===\n{p['text']}" for i, p in enumerate(saved_pages, 1))


# ---------------------------------------------------------------- helpers
def check_key(key: str | None) -> None:
    if not DEVICE_KEY or key != DEVICE_KEY:
        raise HTTPException(401, "bad device key")


def _votes_list(j: dict) -> list:
    return [j["votes"][k] for k in sorted(j["votes"])]


def _finish_locked(outcome: str, reason: str | None = None, answer: str | None = None,
                   **extra) -> None:
    """Mark the active job done and stop any reads still running. Caller must hold `lock`."""
    me = asyncio.current_task()
    for t in job["tasks"]:
        if t is not me and not t.done():
            t.cancel()   # result no longer matters; saves time and API cost
    job.update(
        status="done",
        done_at=time.time(),
        result={
            "outcome": outcome,                       # "answer" | "saved" | "retake" | "error"
            "answer": answer,                         # "A".."H" or None
            "index": VALID.index(answer) + 1 if answer else 0,  # 1-based buzz count
            "display": False,                         # True: show on the screen instead of buzzing
            "reason": reason,
            "votes": _votes_list(job),
            **extra,
        },
    )
    log.info("job %s done in %.1f s: %s", job["id"], job["done_at"] - job["created"], job["result"])
    if last_debug["job_id"] == job["id"]:
        last_debug["result"] = dict(job["result"], seconds=round(job["done_at"] - job["created"], 1))
    _spawn(_push_result(job["id"]))   # send it to the button board right away if it's connected


def _spawn(coro) -> None:
    t = asyncio.create_task(coro)
    _bg.add(t)
    t.add_done_callback(_bg.discard)


async def _push_result(job_id: str) -> None:
    """Deliver a finished result over the button board's open connection, then close the job.
    If the button board isn't connected, the result waits for GET /job/{id} (or a reconnect)."""
    global job
    async with lock:
        ws = button_ws
        if ws is None or job is None or job["id"] != job_id or job["status"] != "done":
            return
        out = {"event": "result", "job_id": job_id, "status": "done", **job["result"]}
        try:
            await ws.send_json(out)
        except Exception as e:
            log.warning("could not push result to button: %r", e)
            return
        job = None  # closed: button can create new jobs again
        log.info("job %s result pushed to button; closed", job_id)


async def _create_job(battery_pct, mode: str = "question") -> tuple[int, dict]:
    """Shared by POST /button and the button WebSocket. Returns (http_status, body)."""
    global job
    async with lock:
        _expire_locked()
        if job is not None:
            return 409, {"busy": True, "job_id": job["id"]}
        ws = camera_ws
        if ws is None:
            return 503, {"camera": "offline"}
        new_id = uuid.uuid4().hex[:10]
        try:
            await ws.send_json({"cmd": "capture", "job_id": new_id,
                                "shots": 8, "keep": IMAGES_EXPECTED})
        except Exception as e:
            log.warning("could not reach camera: %r", e)
            return 503, {"camera": "unreachable"}
        job = {
            "id": new_id,
            "status": "capturing",       # capturing -> done
            "created": time.time(),
            "first_image_at": None,
            "received": set(),           # ranks received
            "votes": {},                 # rank -> letter / "UNCLEAR"
            "expected": None,            # set when the camera says it's done sending
            "tasks": [],
            "battery_pct": battery_pct,
            "mode": mode,                # "question" or "save"
            "context": _pages_context() if mode == "question" else None,
            "quotes": {},                # rank -> supporting quote (saved-page questions)
            "images": {},                # rank -> jpeg (save mode)
            "save_started": False,
        }
        last_debug.update(job_id=new_id, created=job["created"], images={}, replies={}, result=None,
                          mode=mode)
        log.info("job %s (%s) created and sent to camera (battery %s%%, %d saved pages)",
                 new_id, mode, battery_pct, len(saved_pages))
        return 200, {"job_id": new_id}


def _expire_locked() -> None:
    """Time out stuck jobs so the button never gets locked out forever."""
    global job
    if job is None:
        return
    now = time.time()
    if job["status"] == "done":
        if now - job["done_at"] > RESULT_HOLD_S:
            log.warning("job %s result never collected; closing", job["id"])
            job = None
        return
    if now - job["created"] > JOB_TIMEOUT_S:
        _finish_locked("error", "job timed out")


def _get_job_locked(job_id: str) -> dict:
    _expire_locked()
    if job is None or job["id"] != job_id:
        raise HTTPException(404, "no such active job")
    return job


def _decide_locked(j: dict) -> None:
    """Finish early when the outcome can no longer change. Caller must hold `lock`."""
    if j["status"] == "done":
        return
    counts = Counter(v for v in j["votes"].values() if v != "UNCLEAR")
    best, n = counts.most_common(1)[0] if counts else (None, 0)
    if n >= REQUIRED_AGREEMENT:
        if j["context"]:
            quote = next((j["quotes"][r] for r in sorted(j["quotes"])
                          if j["votes"].get(r) == best and j["quotes"][r]), "")
            _finish_locked("answer", answer=best, display=True, quote=quote)
        else:
            _finish_locked("answer", answer=best)
        return
    expected = j["expected"] if j["expected"] is not None else IMAGES_EXPECTED
    remaining = expected - len(j["votes"])
    if n + remaining < REQUIRED_AGREEMENT:
        _finish_locked("retake", reason=f"agreement below {REQUIRED_AGREEMENT}/{expected}")


async def _ask(model: str, jpeg: bytes, prompt: str = PROMPT, max_tokens: int = MAX_TOKENS):
    return await client.messages.create(
        model=model,
        max_tokens=max_tokens,  # room for thinking + the reply
        extra_body={"output_config": {"effort": EFFORT}} if EFFORT else None,
        messages=[{
            "role": "user",
            "content": [
                {"type": "image", "source": {
                    "type": "base64", "media_type": "image/jpeg",
                    "data": base64.b64encode(jpeg).decode()}},
                {"type": "text", "text": prompt},
            ],
        }],
    )


async def _ask_with_fallback(jpeg: bytes, prompt: str, max_tokens: int = MAX_TOKENS):
    msg = await _ask(MODEL, jpeg, prompt, max_tokens)
    if msg.stop_reason == "refusal" and FALLBACK_MODEL and FALLBACK_MODEL != MODEL:
        log.warning("%s declined this photo; re-reading with %s", MODEL, FALLBACK_MODEL)
        return await _ask(FALLBACK_MODEL, jpeg, prompt, max_tokens), f" [via fallback {FALLBACK_MODEL}]"
    return msg, ""


async def read_one(jpeg: bytes, job_id: str | None = None, rank: int | None = None,
                   context: str | None = None) -> tuple[str, str]:
    """Ask the vision model about one image. Returns (letter 'A'..'H' or 'UNCLEAR', quote).
    The quote is only asked for when saved pages are given as context."""
    t0 = time.time()
    msg, via = await _ask_with_fallback(jpeg, build_prompt(context))
    text = "".join(b.text for b in msg.content if b.type == "text").strip()
    if not text:   # e.g. thinking used up max_tokens, or a refusal: say so instead of a blank
        log.warning("model returned no answer text (stop_reason=%s)", msg.stop_reason)
        text = f"(no answer text; stop_reason={msg.stop_reason})"
    ans = parse_answer(text)
    quote = parse_quote(text) if context else ""
    text += via
    log.info("image read in %.1f s: %r -> %s", time.time() - t0, text[:80], ans)
    if job_id is not None and last_debug["job_id"] == job_id:
        last_debug["replies"][rank] = {"text": text, "vote": ans, "secs": round(time.time() - t0, 1)}
    return ans, quote


async def analyze_one(job_id: str, rank: int, jpeg: bytes) -> None:
    try:
        ctx = job["context"] if job is not None and job["id"] == job_id else None
        vote, quote = await read_one(jpeg, job_id, rank, ctx)
    except asyncio.CancelledError:
        if last_debug["job_id"] == job_id:
            last_debug["replies"].setdefault(rank, {"text": "(not needed: answer already decided)",
                                                    "vote": "-", "secs": None})
        return
    except Exception as e:
        log.error("vision call failed: %r", e)
        vote, quote = "UNCLEAR", ""
        if last_debug["job_id"] == job_id:
            last_debug["replies"][rank] = {"text": f"AI call failed: {e!r}"[:300], "vote": vote, "secs": None}
    async with lock:
        if job is None or job["id"] != job_id or job["status"] == "done":
            return
        job["votes"][rank] = vote
        job["quotes"][rank] = quote
        _decide_locked(job)


async def transcribe_page(job_id: str, rank: int, jpeg: bytes) -> None:
    """Save mode: transcribe one page photo and keep it in memory."""
    t0 = time.time()
    try:
        msg, via = await _ask_with_fallback(jpeg, TRANSCRIBE_PROMPT, TRANSCRIBE_MAX_TOKENS)
        text = "".join(b.text for b in msg.content if b.type == "text").strip()
        if not text:
            text = f"(no text; stop_reason={msg.stop_reason})"
    except asyncio.CancelledError:
        return
    except Exception as e:
        log.error("transcription failed: %r", e)
        text, via = f"AI call failed: {e!r}"[:300], ""
    readable = (len(text) >= 15 and not text.upper().startswith("UNREADABLE")
                and not text.startswith("(no text") and not text.startswith("AI call failed"))
    log.info("page transcribed in %.1f s (%d chars, readable=%s)", time.time() - t0, len(text), readable)
    if last_debug["job_id"] == job_id:
        last_debug["replies"][rank] = {"text": text + via, "vote": "saved" if readable else "unreadable",
                                       "secs": round(time.time() - t0, 1)}
    async with lock:
        if job is None or job["id"] != job_id or job["status"] == "done":
            return
        if not readable:
            _finish_locked("retake", reason="page unreadable")
            return
        now = time.time()
        saved_pages.append({"text": text, "saved_at": now, "last_used": now, "job_id": job_id})
        while len(saved_pages) > MAX_PAGES:
            saved_pages.pop(0)
        _finish_locked("saved", pages=len(saved_pages))


def _start_transcribe_locked(j: dict, rank: int) -> None:
    j["save_started"] = True
    j["tasks"].append(asyncio.create_task(transcribe_page(j["id"], rank, j["images"][rank])))


def _add_image_locked(j: dict, rank: int, data: bytes) -> str | None:
    """Start reading one image right away. Returns an error string or None."""
    if j["status"] == "done":
        return "job already finished"
    if not 0 <= rank < IMAGES_EXPECTED:
        return "rank out of range"
    if len(data) > MAX_IMAGE_BYTES:
        return "image too large"
    if not data.startswith(b"\xff\xd8"):
        return "not a JPEG"
    if rank in j["received"]:
        return None  # duplicate; ignore
    j["received"].add(rank)
    if last_debug["job_id"] == j["id"]:
        last_debug["images"][rank] = data
    if j["first_image_at"] is None:
        j["first_image_at"] = time.time()
        log.info("job %s first photo after %.1f s", j["id"], j["first_image_at"] - j["created"])
    if j["mode"] == "save":
        j["images"][rank] = data
        if rank == 0 and not j["save_started"]:      # rank 0 = the sharpest photo
            _start_transcribe_locked(j, 0)
        return None
    task = asyncio.create_task(analyze_one(j["id"], rank, data))
    j["tasks"].append(task)
    return None


def _submit_locked(j: dict) -> None:
    """Camera has sent everything it's going to send."""
    if j["status"] == "done":
        return
    j["expected"] = len(j["received"])
    log.info("job %s: camera sent %d photos", j["id"], j["expected"])
    if j["mode"] == "save":
        if not j["images"]:
            _finish_locked("retake", reason="no page photo received")
        elif not j["save_started"]:                  # sharpest photo didn't arrive: use the best one that did
            _start_transcribe_locked(j, min(j["images"]))
        return
    if j["expected"] < REQUIRED_AGREEMENT:
        _finish_locked("retake", reason=f"only {j['expected']} images received")
        return
    _decide_locked(j)


# ---------------------------------------------------------------- debug page
# Open https://<your-service>.onrender.com/debug?key=<DEVICE_KEY> in a browser to see the last
# press's photos exactly as the AI received them, with what the AI answered for each.
def _check_query_key(key: str | None) -> None:
    if not DEVICE_KEY or not key or not hmac.compare_digest(key, DEVICE_KEY):
        raise HTTPException(401, "add ?key=<your DEVICE_KEY> to the address")


@app.get("/debug", response_class=HTMLResponse)
async def debug_page(key: str | None = None):
    _check_query_key(key)
    d = last_debug
    esc = html_lib.escape
    if d["job_id"] is None:
        body = "<p>No presses since the server last started. Press the button, then reload.</p>"
    else:
        ago = int(time.time() - d["created"])
        r = d["result"]
        if r is None:
            summary = "still running... reload in a few seconds"
        else:
            summary = (f"<b>{esc(str(r.get('outcome')))}</b>"
                       f"{' ' + esc(str(r.get('answer'))) if r.get('answer') else ''}"
                       f"{' (' + esc(str(r.get('reason'))) + ')' if r.get('reason') else ''}"
                       f" in {r.get('seconds')} s")
        body = (f"<p>Job <code>{esc(d['job_id'])}</code> ({esc(str(d.get('mode')))}), {ago} s ago. "
                f"Model: <code>{esc(MODEL)}</code><br>Result: {summary}"
                f"{'<br>Screen quote: &ldquo;' + esc(str(r.get('quote'))) + '&rdquo;' if r and r.get('quote') else ''}"
                f"</p>")
        for rank in sorted(d["images"]):
            rep = d["replies"].get(rank, {"text": "(still reading)", "vote": "", "secs": None})
            size_kb = len(d["images"][rank]) // 1024
            secs = rep.get("secs")
            took = " (%s s)" % secs if secs is not None else ""
            body += (f"<figure><figcaption>Photo {rank + 1}: vote <b>{esc(str(rep['vote']))}</b>, "
                     f"AI said &ldquo;{esc(str(rep['text']))}&rdquo;"
                     f"{took}, {size_kb} KB</figcaption>"
                     f"<a href='/debug/img/{rank}?key={esc(key)}'>"
                     f"<img src='/debug/img/{rank}?key={esc(key)}' alt='photo {rank + 1}'></a></figure>")
    _prune_pages()
    body += f"<h2>Saved pages ({len(saved_pages)})</h2>"
    if not saved_pages:
        body += "<p>None. Hold the button 3&ndash;10 s to save a page.</p>"
    for i, p in enumerate(saved_pages, 1):
        body += (f"<figure><figcaption>Page {i}, saved {int(time.time() - p['saved_at'])} s ago</figcaption>"
                 f"<pre style='white-space:pre-wrap;margin:6px 0 0'>{esc(p['text'])}</pre></figure>")
    page = f"""<!doctype html><html><head><meta charset=utf-8>
<meta name=viewport content="width=device-width,initial-scale=1"><title>Last press</title>
<style>body{{font-family:system-ui,sans-serif;margin:16px;background:#f6f6f6;color:#111}}
figure{{margin:16px 0;background:#fff;padding:8px;border-radius:8px}}
img{{width:100%;height:auto;display:block;margin-top:6px}}
@media (prefers-color-scheme:dark){{body{{background:#161616;color:#eee}}figure{{background:#222}}}}</style>
</head><body><h1>Last press</h1>{body}<p><a href="?key={esc(key)}">Reload</a>
(tap a photo to open it full size)</p></body></html>"""
    return HTMLResponse(page, headers={"Cache-Control": "no-store"})


@app.get("/debug/img/{rank}")
async def debug_image(rank: int, key: str | None = None):
    _check_query_key(key)
    data = last_debug["images"].get(rank)
    if data is None:
        raise HTTPException(404, "no such photo")
    return Response(content=data, media_type="image/jpeg", headers={"Cache-Control": "no-store"})


# ---------------------------------------------------------------- routes
@app.get("/")
async def health():
    async with lock:
        _expire_locked()
        return {"ok": True, "camera_connected": camera_ws is not None,
                "button_connected": button_ws is not None, "model": MODEL,
                "pages_saved": (_prune_pages(), len(saved_pages))[1],
                "active_job": None if job is None else
                {"id": job["id"], "status": job["status"]}}


@app.post("/button")
async def button(request: Request, x_device_key: str | None = Header(None)):
    """Button board (fallback path): create a job and push it to the camera."""
    check_key(x_device_key)
    try:
        body = await request.json()
    except Exception:
        body = {}
    mode = body.get("mode") if body.get("mode") in ("question", "save") else "question"
    status, out = await _create_job(body.get("battery_pct"), mode)
    if status != 200:
        raise HTTPException(status, out)
    return out


def _clear_pages() -> int:
    n = len(saved_pages)
    saved_pages.clear()
    log.info("saved pages cleared (%d)", n)
    return n


@app.post("/pages/clear")
async def pages_clear(x_device_key: str | None = Header(None)):
    """Button board (fallback path): forget all saved pages."""
    check_key(x_device_key)
    async with lock:
        return {"cleared": _clear_pages()}


@app.websocket("/button/ws")
async def button_socket(ws: WebSocket):
    """Button board keeps this open. It sends {"event":"press","mode":"question"|"save"}; the
    server answers {"event":"accepted"|"busy"|"camera_offline"} at once and
    {"event":"result",...} when done. {"event":"clear"} -> {"event":"cleared","count":n}."""
    global button_ws
    if not DEVICE_KEY or ws.headers.get("x-device-key") != DEVICE_KEY:
        await ws.close(code=1008)
        return
    await ws.accept()
    old, button_ws = button_ws, ws
    if old is not None:
        try:
            await old.close()
        except Exception:
            pass
    log.info("button connected")
    # A result that finished while the button was disconnected is delivered now
    async with lock:
        pending = job["id"] if job is not None and job["status"] == "done" else None
    if pending:
        _spawn(_push_result(pending))
    try:
        while True:
            text = await ws.receive_text()
            try:
                msg = json.loads(text)
            except json.JSONDecodeError:
                continue
            if msg.get("event") == "clear":
                async with lock:
                    n = _clear_pages()
                await ws.send_json({"event": "cleared", "count": n})
                continue
            if msg.get("event") != "press":
                continue
            mode = msg.get("mode") if msg.get("mode") in ("question", "save") else "question"
            status, out = await _create_job(msg.get("battery_pct"), mode)
            if status == 200:
                await ws.send_json({"event": "accepted", "job_id": out["job_id"]})
            elif status == 409:
                await ws.send_json({"event": "busy", "job_id": out["job_id"]})
            else:
                await ws.send_json({"event": "camera_offline"})
    except WebSocketDisconnect:
        pass
    except Exception as e:
        log.warning("button socket error: %r", e)
    finally:
        if button_ws is ws:
            button_ws = None
            log.info("button disconnected")


async def _handle_ws_bytes(data: bytes) -> None:
    if len(data) <= WS_HEADER:
        log.warning("short binary message from camera (%d bytes)", len(data))
        return
    rank = data[0]
    job_id = data[1:WS_HEADER].decode("ascii", "replace")
    jpeg = data[WS_HEADER:]
    async with lock:
        _expire_locked()
        if job is None or job["id"] != job_id:
            log.warning("photo for unknown job %s ignored", job_id)
            return
        err = _add_image_locked(job, rank, jpeg)
        if err:
            log.warning("job %s photo %d rejected: %s", job_id, rank, err)
        else:
            log.info("job %s photo %d received (%d bytes), reading now", job_id, rank, len(jpeg))


async def _handle_ws_text(text: str) -> None:
    try:
        msg = json.loads(text)
    except json.JSONDecodeError:
        log.info("camera says: %s", text[:200])
        return
    event = msg.get("event")
    job_id = msg.get("job_id")
    if event in ("submit", "fail"):
        async with lock:
            _expire_locked()
            if job is None or job["id"] != job_id:
                return
            if event == "submit":
                _submit_locked(job)
            elif job["status"] != "done":
                _finish_locked("retake", reason=msg.get("reason", "camera failure"))
        return
    log.info("camera says: %s", text[:200])


@app.websocket("/camera/ws")
async def camera_socket(ws: WebSocket):
    """Camera board keeps this open. Jobs go down it; photos and status come back up it."""
    global camera_ws
    if not DEVICE_KEY or ws.headers.get("x-device-key") != DEVICE_KEY:
        await ws.close(code=1008)
        return
    await ws.accept()
    old, camera_ws = camera_ws, ws   # a reconnecting camera replaces any stale socket
    if old is not None:
        try:
            await old.close()
        except Exception:
            pass
    log.info("camera connected")
    try:
        while True:
            msg = await ws.receive()
            if msg["type"] == "websocket.disconnect":
                break
            if msg.get("bytes") is not None:
                await _handle_ws_bytes(msg["bytes"])
            elif msg.get("text") is not None:
                await _handle_ws_text(msg["text"])
    except WebSocketDisconnect:
        pass
    except Exception as e:
        log.warning("camera socket error: %r", e)
    finally:
        if camera_ws is ws:
            camera_ws = None
            log.info("camera disconnected")


# ---- older HTTP upload path (still supported)
@app.post("/camera/{job_id}/image/{rank}")
async def camera_image(job_id: str, rank: int, request: Request,
                       x_device_key: str | None = Header(None)):
    check_key(x_device_key)
    data = await request.body()
    async with lock:
        j = _get_job_locked(job_id)
        err = _add_image_locked(j, rank, data)
        if err:
            raise HTTPException(400, err)
    return {"ok": True, "received": rank, "bytes": len(data)}


@app.post("/camera/{job_id}/submit")
async def camera_submit(job_id: str, x_device_key: str | None = Header(None)):
    check_key(x_device_key)
    async with lock:
        j = _get_job_locked(job_id)
        _submit_locked(j)
        return {"ok": True, "status": j["status"]}


@app.post("/camera/{job_id}/fail")
async def camera_fail(job_id: str, request: Request, x_device_key: str | None = Header(None)):
    """Camera board couldn't capture/upload: tell the user to retake."""
    check_key(x_device_key)
    try:
        reason = (await request.json()).get("reason", "camera failure")
    except Exception:
        reason = "camera failure"
    async with lock:
        j = _get_job_locked(job_id)
        if j["status"] != "done":
            _finish_locked("retake", reason=reason)
    return {"ok": True}


@app.get("/job/{job_id}")
async def job_status(job_id: str, x_device_key: str | None = Header(None)):
    """Button board: poll for the result. Delivering a finished result closes the job."""
    global job
    check_key(x_device_key)
    async with lock:
        j = _get_job_locked(job_id)
        if j["status"] != "done":
            return {"status": j["status"]}
        out = {"status": "done", **j["result"]}
        job = None  # closed: button can create new jobs again
        log.info("job %s result delivered; closed", job_id)
        return out
