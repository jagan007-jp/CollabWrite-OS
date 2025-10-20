import { FormEvent, useEffect, useMemo, useRef, useState } from "react";
import "./App.css";

const API_BASE = (import.meta as any).env?.VITE_API_BASE ?? "http://localhost:2384";

type ConnectionState = "connecting" | "open" | "closed";

type Activity = {
  id: string;
  version: number;
  user: string;
  color: string;
  message: string;
  timestamp: number;
};

type DiffResult =
  | { type: "insert"; position: number; text: string }
  | { type: "delete"; position: number; length: number; removedText: string }
  | {
      type: "replace";
      position: number;
      deleteLength: number;
      insertText: string;
      removedText: string;
    };

const pastelPalette = [
  "#38bdf8",
  "#f472b6",
  "#facc15",
  "#34d399",
  "#a855f7",
  "#fb7185",
  "#22d3ee",
  "#f97316"
];

const randomElement = <T,>(items: T[]): T => items[Math.floor(Math.random() * items.length)];

const defaultName = () => {
  const adjectives = ["Swift", "Clever", "Brave", "Lively", "Calm", "Bold"];
  const animals = ["Fox", "Otter", "Hawk", "Lynx", "Panda", "Whale"];
  return `${randomElement(adjectives)}${randomElement(animals)}${Math.floor(Math.random() * 90 + 10)}`;
};

function computeDiff(previous: string, next: string): DiffResult | null {
  if (previous === next) {
    return null;
  }
  let start = 0;
  const prevLength = previous.length;
  const nextLength = next.length;

  while (start < prevLength && start < nextLength && previous[start] === next[start]) {
    start++;
  }

  let prevEnd = prevLength - 1;
  let nextEnd = nextLength - 1;

  while (prevEnd >= start && nextEnd >= start && previous[prevEnd] === next[nextEnd]) {
    prevEnd--;
    nextEnd--;
  }

  if (nextLength > prevLength) {
    const inserted = next.slice(start, nextEnd + 1);
    return { type: "insert", position: start, text: inserted };
  }

  if (nextLength < prevLength) {
    const removedText = previous.slice(start, prevEnd + 1);
    return { type: "delete", position: start, length: prevEnd - start + 1, removedText };
  }

  const removedText = previous.slice(start, prevEnd + 1);
  const inserted = next.slice(start, nextEnd + 1);
  return {
    type: "replace",
    position: start,
    deleteLength: removedText.length,
    insertText: inserted,
    removedText
  };
}

function formatActivityMessage(action: string, text: string): string {
  const displayText = text.length > 24 ? `${text.slice(0, 24)}...` : text || "...";
  if (action === "insert") {
    return `Inserted "${displayText}"`;
  }
  if (action === "delete") {
    return `Deleted "${displayText}"`;
  }
  return action || "Edit";
}

function App() {
  const [documentText, setDocumentText] = useState("");
  const [version, setVersion] = useState(0);
  const [connection, setConnection] = useState<ConnectionState>("connecting");
  const [activities, setActivities] = useState<Activity[]>([]);
  const [userName, setUserName] = useState(defaultName);
  const [userColor, setUserColor] = useState(() => randomElement(pastelPalette));
  const [statusMessage, setStatusMessage] = useState<string | null>(null);

  const editorRef = useRef<HTMLDivElement | null>(null);
  const prevContentRef = useRef("");
  const suppressRef = useRef(false);
  const reconnectTimeout = useRef<number | undefined>(undefined);

  useEffect(() => {
    const loadInitialDocument = async () => {
      try {
        const response = await fetch(`${API_BASE}/document`);
        if (!response.ok) {
          throw new Error(`Failed to load document (${response.status})`);
        }
        const data = await response.json();
        setDocumentText(data.content ?? "");
        setVersion(data.version ?? 0);
        prevContentRef.current = data.content ?? "";
      } catch (error) {
        console.error(error);
        setStatusMessage("Unable to load the document. Please check the backend.");
      }
    };
    loadInitialDocument();
  }, []);

  useEffect(() => {
    const connectStream = () => {
      setConnection("connecting");
      const source = new EventSource(`${API_BASE}/stream`);

      source.onopen = () => {
        setConnection("open");
        setStatusMessage(null);
      };

      source.onmessage = (event) => {
        try {
          const payload = JSON.parse(event.data);
          suppressRef.current = true;
          setDocumentText(payload.content ?? "");
          prevContentRef.current = payload.content ?? "";
          setVersion(payload.version ?? 0);
          const trimmed = (payload.text as string | undefined)?.trim() ?? "";
          const activity: Activity = {
            id: `${payload.version}-${payload.user}-${Math.random().toString(36).slice(2, 8)}`,
            version: payload.version ?? 0,
            user: payload.user ?? "Unknown",
            color: payload.color ?? "#64748b",
            message: formatActivityMessage(payload.action ?? "", trimmed),
            timestamp: Date.now()
          };
          setActivities((prev) => [activity, ...prev].slice(0, 25));
        } catch (err) {
          console.error("Failed to parse stream payload", err);
        } finally {
          setTimeout(() => {
            suppressRef.current = false;
          }, 0);
        }
      };

      source.onerror = () => {
        setConnection("closed");
        setStatusMessage("Disconnected from live updates. Reconnecting…");
        source.close();
        if (reconnectTimeout.current) {
          window.clearTimeout(reconnectTimeout.current);
        }
        reconnectTimeout.current = window.setTimeout(connectStream, 2000);
      };

      return () => {
        if (reconnectTimeout.current) {
          window.clearTimeout(reconnectTimeout.current);
        }
        source.close();
      };
    };

    const disconnect = connectStream();
    return disconnect;
  }, []);

  useEffect(() => {
    const editor = editorRef.current;
    if (editor && editor.textContent !== documentText) {
      editor.textContent = documentText;
    }
  }, [documentText]);

  const collaboratorMap = useMemo(() => {
    const map = new Map<string, { color: string; lastSeen: number }>();
    activities.forEach((activity) => {
      map.set(activity.user, { color: activity.color, lastSeen: activity.timestamp });
    });
    return map;
  }, [activities]);

  const handleNameChange = (event: FormEvent<HTMLInputElement>) => {
    setUserName(event.currentTarget.value);
  };

  const handleEditorInput = () => {
    if (suppressRef.current) {
      return;
    }
    const editor = editorRef.current;
    if (!editor) return;
    const nextContent = editor.textContent ?? "";
    const diff = computeDiff(prevContentRef.current, nextContent);
    prevContentRef.current = nextContent;
    setDocumentText(nextContent);

    if (!diff) {
      return;
    }

    const enqueueRequest = async (payload: URLSearchParams) => {
      try {
        const response = await fetch(`${API_BASE}/edit`, {
          method: "POST",
          headers: { "Content-Type": "application/x-www-form-urlencoded" },
          body: payload.toString()
        });
        if (!response.ok) {
          throw new Error(`Edit failed (${response.status})`);
        }
        setStatusMessage(null);
      } catch (error) {
        console.error(error);
        setStatusMessage("Failed to sync change with the server.");
      }
    };

    if (diff.type === "insert") {
      const params = new URLSearchParams();
      params.set("type", "insert");
      params.set("position", String(diff.position));
      params.set("text", diff.text);
      params.set("user", userName);
      params.set("color", userColor);
      enqueueRequest(params);
      return;
    }

    if (diff.type === "delete") {
      const params = new URLSearchParams();
      params.set("type", "delete");
      params.set("position", String(diff.position));
      params.set("length", String(diff.length));
      params.set("user", userName);
      params.set("color", userColor);
      enqueueRequest(params);
      return;
    }

    if (diff.type === "replace") {
      if (diff.deleteLength > 0) {
        const deleteParams = new URLSearchParams();
        deleteParams.set("type", "delete");
        deleteParams.set("position", String(diff.position));
        deleteParams.set("length", String(diff.deleteLength));
        deleteParams.set("user", userName);
        deleteParams.set("color", userColor);
        enqueueRequest(deleteParams);
      }
      if (diff.insertText.length > 0) {
        const insertParams = new URLSearchParams();
        insertParams.set("type", "insert");
        insertParams.set("position", String(diff.position));
        insertParams.set("text", diff.insertText);
        insertParams.set("user", userName);
        insertParams.set("color", userColor);
        enqueueRequest(insertParams);
      }
    }
  };

  const setColor = (hex: string) => {
    setUserColor(hex);
  };

  return (
    <div className="layout">
      <aside className="sidebar">
        <div className="brand">
          <div className="brand__logo">CW</div>
          <div>
            <h1>CollabWrite</h1>
            <p>Multi-user OS-driven document editing</p>
          </div>
        </div>

        <section className="panel">
          <header>
            <span className="panel__title">Your profile</span>
          </header>
          <label className="field">
            <span>Name</span>
            <input value={userName} onInput={handleNameChange} maxLength={32} />
          </label>
          <div className="field">
            <span>Cursor color</span>
            <div className="color-options">
              {pastelPalette.map((color) => (
                <button
                  key={color}
                  className={`color-swatch ${color === userColor ? "color-swatch--selected" : ""}`}
                  style={{ backgroundColor: color }}
                  onClick={() => setColor(color)}
                  aria-label={`Choose ${color}`}
                />
              ))}
            </div>
          </div>
        </section>

        <section className="panel">
          <header>
            <span className="panel__title">Collaborators</span>
            <span className="badge">{collaboratorMap.size}</span>
          </header>
          <div className="collaborators">
            {collaboratorMap.size === 0 && <p className="empty">Waiting for friends to join…</p>}
            {Array.from(collaboratorMap.entries()).map(([name, data]) => (
              <div className="collaborator" key={name}>
                <div className="collaborator__avatar" style={{ backgroundColor: data.color }}>
                  {name.slice(0, 2).toUpperCase()}
                </div>
                <div>
                  <p className="collaborator__name">{name}</p>
                  <p className="collaborator__time">
                    version synced at{" "}
                    {new Date(data.lastSeen).toLocaleTimeString([], { hour: "2-digit", minute: "2-digit" })}
                  </p>
                </div>
              </div>
            ))}
          </div>
        </section>

        <section className="panel">
          <header>
            <span className="panel__title">Activity</span>
          </header>
          <div className="activity">
            {activities.length === 0 && <p className="empty">No edits yet — start typing!</p>}
            {activities.map((entry) => (
              <div className="event" key={entry.id}>
                <div className="event__indicator" style={{ backgroundColor: entry.color }} />
                <div>
                  <p className="event__title">
                    <span className="event__user" style={{ color: entry.color }}>
                      {entry.user}
                    </span>{" "}
                    {entry.message}
                  </p>
                  <p className="event__meta">
                    version {entry.version} ·{" "}
                    {new Date(entry.timestamp).toLocaleTimeString([], {
                      hour: "2-digit",
                      minute: "2-digit",
                      second: "2-digit"
                    })}
                  </p>
                </div>
              </div>
            ))}
          </div>
        </section>
      </aside>

      <main className="main">
        <header className="status">
          <div className={`status__dot status__dot--${connection}`} />
          <span className="status__label">
            {connection === "open" && "Live"}
            {connection === "connecting" && "Connecting"}
            {connection === "closed" && "Reconnecting"}
          </span>
          <span className="status__version">version {version}</span>
        </header>

        {statusMessage && <div className="status-message">{statusMessage}</div>}

        <div
          className="editor"
          ref={editorRef}
          contentEditable
          spellCheck={false}
          suppressContentEditableWarning
          onInput={handleEditorInput}
          role="textbox"
          aria-multiline="true"
          aria-label="Collaborative document"
        />

        <footer className="footer">
          <p>
            Backend: POSIX C server with processes & threads · Frontend: React + SSE live updates · API base{" "}
            <code>{API_BASE}</code>
          </p>
        </footer>
      </main>
    </div>
  );
}

export default App;
