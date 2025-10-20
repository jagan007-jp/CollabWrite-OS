# CollabWrite

Collaborative document editor that highlights operating-system concepts:

- **Backend (C)**: multi-process server where each client connection runs in its own process and every edit is handled in a dedicated thread. Shared document state lives in an anonymous shared `mmap` region protected with process-aware mutexes and condition variables. Live updates are delivered over Server-Sent Events (SSE).
- **Frontend (React)**: modern, polished single-page app that streams updates from the backend, visualises collaborator activity, and turns local edits into granular insert/delete actions.

## Project layout

```
backend/   # C server (build with make)
frontend/  # React + Vite UI
```

## Prerequisites

- C toolchain with `gcc` or `clang` and POSIX threads.
- Node.js 18+ and npm (or pnpm/yarn) for the frontend.
- Two terminals: one for the server, one for the UI.

## Backend

```bash
cd backend
make
./server
```

The server listens on port `8080` by default. Set `DATABASE_URL` (already present in your `.env`) before launching if you need it for downstream integrations; it is logged on startup so you can confirm the value that was picked up.

### API surface

- `GET /document` – returns the current content plus version.
- `POST /edit` – accepts `application/x-www-form-urlencoded` payloads with:
  - `type=insert|delete`
  - `position=<int>`
  - `text=<string>` (insert only)
  - `length=<int>` (delete only)
  - `user`, `color` for collaborator metadata
- `GET /stream` – SSE endpoint streaming every committed edit (document snapshot + metadata).
- `OPTIONS *` – CORS pre-flight support for the endpoints above.

## Frontend

```bash
cd frontend
npm install
npm run dev
```

The dev server runs on `http://localhost:5173` and targets the backend at `http://localhost:8080` by default. Override via `VITE_API_BASE` if you change the backend address:

```bash
VITE_API_BASE=http://localhost:9000 npm run dev
```

### UX highlights

- Responsive, glassmorphism-inspired layout with collaborator roster and activity timeline.
- Live status badge reflecting SSE connection state.
- Automatic diffing of local edits into minimal insert/delete operations.
- Color-coded collaborator activity mirroring the metadata broadcast by the backend.

## Suggested workflow

1. Export `DATABASE_URL` (or source your `.env`) if required.
2. Build and run the C server: `cd backend && make && ./server`.
3. In another terminal start the UI: `cd frontend && npm install && npm run dev`.
4. Open the UI in multiple browser windows to simulate collaborators.

## Notes

- The backend never rewinds shared memory; if you restart the server, a fresh shared segment is created and all document state resets.
- Because each edit runs inside its own `pthread`, behavioural issues like deadlocks or race conditions can be explored by tweaking the locking logic.
- If you deploy behind HTTPS, remember to proxy the SSE endpoint accordingly (EventSource follows the same origin policy).
# CollabWrite-OS
