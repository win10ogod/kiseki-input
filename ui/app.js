const form = document.querySelector("#config-form");
const save = document.querySelector("#save");
const status = document.querySelector("#status");
const subtitle = document.querySelector("#subtitle");

const teachFiles = document.querySelector("#teach-files");
const teachVideo = document.querySelector("#teach-video");
const teachAudio = document.querySelector("#teach-audio");
const teachTranscript = document.querySelector("#teach-transcript");
const teachTitle = document.querySelector("#teach-title");
const teachCounts = document.querySelector("#teach-counts");
const frameList = document.querySelector("#frame-list");
const eventList = document.querySelector("#event-list");
const frameImage = document.querySelector("#frame-image");
const videoPlayer = document.querySelector("#video-player");
const audioPlayer = document.querySelector("#audio-player");
const transcriptText = document.querySelector("#transcript-text");
const instructionText = document.querySelector("#instruction-text");
const selectionLabel = document.querySelector("#selection-label");
const playFrames = document.querySelector("#play-frames");
const pauseFrames = document.querySelector("#pause-frames");
const annotationText = document.querySelector("#annotation-text");
const addAnnotation = document.querySelector("#add-annotation");
const downloadAnnotations = document.querySelector("#download-annotations");
const annotationList = document.querySelector("#annotation-list");

const csrfToken = document.querySelector('meta[name="kiseki-token"]')?.content || "";

let config = null;
let bundleGeneration = 0;
let transcriptGeneration = 0;
function emptyBundle() {
  return {
    files: new Map(),
    manifest: null,
    timeline: null,
    events: [],
    actions: [],
    videoKeyframes: null,
    annotations: [],
    frameUrls: new Map(),
    videoUrl: null,
    audioUrl: null,
    selectedFrame: null,
    selectedEvent: null,
    playTimer: null
  };
}
let bundle = emptyBundle();

function field(name) {
  return form.elements[name];
}

function setField(name, value) {
  const control = field(name);
  if (control.type === "checkbox") {
    control.checked = Boolean(value);
  } else {
    control.value = value;
  }
}

function readField(name) {
  const control = field(name);
  if (control.type === "checkbox") return control.checked;
  if (control.type === "number") return Number(control.value);
  return control.value;
}

function populate(nextConfig) {
  config = nextConfig;
  setField("webui.host", config.webui.host);
  setField("webui.port", config.webui.port);
  setField("heartbeat.enabled", config.heartbeat.enabled);
  setField("heartbeat.intervalSeconds", config.heartbeat.intervalSeconds);
  setField("heartbeat.notificationEnabled", config.heartbeat.notificationEnabled);
  setField("heartbeat.message", config.heartbeat.message);
  setField("input.defaultBackend", config.input.defaultBackend);
  setField("input.windowsDriver", config.input.windowsDriver);
  setField("input.windowsDriverArgument", config.input.windowsDriverArgument);
  setField("input.linuxDriver", config.input.linuxDriver);
  setField("input.backgroundInputEnabled", config.input.backgroundInputEnabled);
  setField("screenshot.defaultOutputDirectory", config.screenshot.defaultOutputDirectory);
  setField("screenshot.burstFps", config.screenshot.burstFps);
  setField("screenshot.burstFrames", config.screenshot.burstFrames);
  setField("screenshot.format", config.screenshot.format);
  save.disabled = false;
}

function collect() {
  return {
    ...config,
    webui: {
      host: readField("webui.host"),
      port: readField("webui.port")
    },
    heartbeat: {
      enabled: readField("heartbeat.enabled"),
      intervalSeconds: readField("heartbeat.intervalSeconds"),
      notificationEnabled: readField("heartbeat.notificationEnabled"),
      message: readField("heartbeat.message")
    },
    input: {
      defaultBackend: readField("input.defaultBackend"),
      windowsDriver: readField("input.windowsDriver"),
      windowsDriverArgument: readField("input.windowsDriverArgument"),
      linuxDriver: readField("input.linuxDriver"),
      backgroundInputEnabled: readField("input.backgroundInputEnabled")
    },
    screenshot: {
      defaultOutputDirectory: readField("screenshot.defaultOutputDirectory"),
      burstFps: readField("screenshot.burstFps"),
      burstFrames: readField("screenshot.burstFrames"),
      format: readField("screenshot.format")
    }
  };
}

async function readJsonResponse(response) {
  const text = await response.text();
  try {
    return JSON.parse(text);
  } catch {
    return {error: text || `HTTP ${response.status}`};
  }
}

function formatApiError(body, fallback) {
  if (Array.isArray(body?.issues) && body.issues.length > 0) {
    const details = body.issues
      .map((issue) => `${issue.path || "config"}: ${issue.message || "invalid"}`)
      .join("\n");
    return `${body.error || fallback}\n${details}`;
  }
  return body?.error || fallback;
}

async function loadConfig() {
  const response = await fetch("/api/config");
  const body = await readJsonResponse(response);
  if (!response.ok) throw new Error(formatApiError(body, "Failed to load configuration"));
  populate(body);
  status.textContent = "";
}

let saving = false;
async function saveConfig() {
  if (saving || !config) return;
  const headers = {"Content-Type": "application/json"};
  if (csrfToken) headers["X-Kiseki-Token"] = csrfToken;
  const sent = JSON.stringify(collect());
  saving = save.disabled = true;
  try {
    const response = await fetch("/api/config", {method: "PUT", headers, body: sent});
    const body = await readJsonResponse(response);
    if (!response.ok) throw new Error(formatApiError(body, "Failed to save configuration"));
    if (sent !== JSON.stringify(collect())) {
      config = body;
      status.textContent = "Saved. New edits are still unsaved.";
      return;
    }
    populate(body);
    status.textContent = "Saved";
  } finally {
    saving = save.disabled = false;
  }
}

function setView(id) {
  document.querySelectorAll(".tab").forEach((button) => {
    button.classList.toggle("active", button.dataset.view === id);
  });
  document.querySelectorAll(".view").forEach((view) => {
    view.classList.toggle("active", view.id === id);
  });
  subtitle.textContent = id === "teach-view" ? "Teaching" : "Configuration";
  save.style.display = id === "teach-view" ? "none" : "";
}

function normalizePath(path) {
  return path.replaceAll("\\", "/").replace(/^\/+/, "");
}

function addFileToMap(file, state) {
  const full = normalizePath(file.webkitRelativePath || file.name);
  state.files.set(full, file);
  state.files.set(file.name, file);
  const parts = full.split("/");
  if (parts.length > 1) {
    state.files.set(parts.slice(1).join("/"), file);
  }
}

function findFile(path, state = bundle) {
  if (!path) return null;
  const wanted = normalizePath(path);
  if (state.files.has(wanted)) return state.files.get(wanted);
  for (const [name, file] of state.files) {
    if (name.endsWith(`/${wanted}`)) return file;
  }
  return null;
}

async function readTextFile(file) {
  if (!file) return "";
  return await file.text();
}

async function readJsonFile(file) {
  const text = await readTextFile(file);
  return JSON.parse(text);
}

function parseEvents(text) {
  return text
    .split(/\r?\n/)
    .map((line) => line.trim())
    .filter(Boolean)
    .map((line) => JSON.parse(line));
}

function eventLabel(event) {
  if (!event) return "";
  const actionPrefix = event.actionIndex !== undefined ? `#${event.actionIndex} event ${event.index}` : `#${event.index}`;
  if (event.type === "mouse_move") return `${actionPrefix} ${event.timestampMs}ms move ${event.x},${event.y}`;
  if (event.type === "mouse_button") return `${actionPrefix} ${event.timestampMs}ms ${event.button} ${event.state}`;
  if (event.type === "key") return `${actionPrefix} ${event.timestampMs}ms key ${event.key || event.keyCode} ${event.state}`;
  return `${actionPrefix} ${event.timestampMs || 0}ms ${event.type}`;
}

function frameLabel(frame) {
  return `#${frame.index} ${frame.timestampMs}ms`;
}

function setSelectionLabel() {
  const parts = [];
  if (bundle.selectedFrame !== null) parts.push(`frame ${bundle.selectedFrame}`);
  if (bundle.selectedEvent !== null) parts.push(`event ${bundle.selectedEvent}`);
  selectionLabel.textContent = parts.length ? parts.join(" / ") : "No selection";
  addAnnotation.disabled = parts.length === 0;
}

function renderFrames() {
  frameList.replaceChildren();
  const frames = bundle.manifest?.keyframes || [];
  for (const frame of frames) {
    const button = document.createElement("button");
    button.type = "button";
    button.className = "list-item";
    button.textContent = frameLabel(frame);
    button.dataset.index = String(frame.index);
    button.addEventListener("click", () => selectFrame(frame.index));
    frameList.appendChild(button);
  }
  playFrames.disabled = frames.length === 0;
  pauseFrames.disabled = frames.length === 0;
}

function renderEvents() {
  eventList.replaceChildren();
  const actions = bundle.actions.length ? bundle.actions : bundle.events;
  for (const event of actions) {
    const index = event.index !== undefined ? event.index : event.actionIndex;
    const button = document.createElement("button");
    button.type = "button";
    button.className = "list-item";
    button.textContent = eventLabel(event);
    button.dataset.index = String(index);
    button.addEventListener("click", () => selectEvent(index));
    eventList.appendChild(button);
  }
}

function markActive(container, index) {
  container.querySelectorAll(".list-item").forEach((item) => {
    item.classList.toggle("active", item.dataset.index === String(index));
  });
}

function selectFrame(index) {
  const frame = (bundle.manifest?.keyframes || []).find((item) => item.index === index);
  if (!frame) return;
  const file = findFile(frame.path);
  if (file) {
    if (!bundle.frameUrls.has(index)) {
      bundle.frameUrls.set(index, URL.createObjectURL(file));
    }
    frameImage.src = bundle.frameUrls.get(index);
    frameImage.alt = frameLabel(frame);
    frameImage.style.display = "block";
  } else {
    frameImage.removeAttribute("src");
    frameImage.alt = "";
    frameImage.style.display = "none";
  }
  bundle.selectedFrame = index;
  markActive(frameList, index);
  setSelectionLabel();
  renderAnnotations();
}

function selectEvent(index) {
  bundle.selectedEvent = index;
  markActive(eventList, index);
  setSelectionLabel();
  renderAnnotations();
}

function frameDelay(index) {
  const frames = bundle.manifest?.keyframes || [];
  const current = frames[index];
  const next = frames[index + 1];
  if (!current || !next) return 500;
  const delta = Number(next.timestampMs) - Number(current.timestampMs);
  if (!Number.isFinite(delta)) return 500;
  return Math.max(80, delta);
}

function playFrameSequence(index = 0) {
  const frames = bundle.manifest?.keyframes || [];
  if (frames.length === 0) return;
  const frame = frames[index % frames.length];
  selectFrame(frame.index);
  bundle.playTimer = window.setTimeout(() => playFrameSequence((index + 1) % frames.length), frameDelay(index));
}

function pauseFrameSequence() {
  if (bundle.playTimer !== null) {
    window.clearTimeout(bundle.playTimer);
    bundle.playTimer = null;
  }
}

function renderInstruction(text) {
  instructionText.textContent = text || "";
}

function transcriptFromJson(json) {
  if (typeof json.text === "string" && json.text.trim()) return json.text;
  if (Array.isArray(json.segments)) {
    return json.segments.map((segment) => segment.text || "").filter(Boolean).join("\n");
  }
  return JSON.stringify(json, null, 2);
}

async function renderTranscript(file) {
  const generation = ++transcriptGeneration;
  const text = await readTextFile(file);
  if (generation === transcriptGeneration) displayTranscript(text);
}

function displayTranscript(text) {
  if (!text) {
    transcriptText.textContent = "";
    return;
  }
  try {
    transcriptText.textContent = transcriptFromJson(JSON.parse(text));
  } catch {
    transcriptText.textContent = text;
  }
}

function setVideo(file) {
  if (bundle.videoUrl) {
    URL.revokeObjectURL(bundle.videoUrl);
    bundle.videoUrl = null;
  }
  if (!file) {
    videoPlayer.removeAttribute("src");
    videoPlayer.style.display = "none";
    return;
  }
  bundle.videoUrl = URL.createObjectURL(file);
  videoPlayer.src = bundle.videoUrl;
  videoPlayer.style.display = "block";
}

function setAudio(file) {
  if (bundle.audioUrl) {
    URL.revokeObjectURL(bundle.audioUrl);
    bundle.audioUrl = null;
  }
  if (!file) {
    audioPlayer.removeAttribute("src");
    audioPlayer.style.display = "none";
    return;
  }
  bundle.audioUrl = URL.createObjectURL(file);
  audioPlayer.src = bundle.audioUrl;
  audioPlayer.style.display = "block";
}

function safeIndex(value) {
  return typeof value === "number" && Number.isInteger(value) && value >= 0 ? value : null;
}

function renderAnnotations() {
  annotationList.replaceChildren();
  for (const annotation of bundle.annotations) {
    if (!annotation || typeof annotation !== "object") continue;
    const item = document.createElement("div");
    item.className = "annotation";
    const target = [];
    const frameIndex = safeIndex(annotation.frameIndex);
    const eventIndex = safeIndex(annotation.eventIndex);
    if (frameIndex !== null) target.push(`frame ${frameIndex}`);
    if (eventIndex !== null) target.push(`event ${eventIndex}`);
    const actionIndex = safeIndex(annotation.actionIndex);
    if (actionIndex !== null) target.push("action " + actionIndex);
    const title = document.createElement("strong");
    title.textContent = target.join(" / ");
    const body = document.createElement("p");
    body.textContent = annotation.text === undefined || annotation.text === null ? "" : String(annotation.text);
    item.appendChild(title);
    item.appendChild(body);
    annotationList.appendChild(item);
  }
  downloadAnnotations.disabled = bundle.annotations.length === 0;
}

function addCurrentAnnotation() {
  const text = annotationText.value.trim();
  if (!text) return;
  const annotation = {
    id: `annotation-${bundle.annotations.length + 1}`,
    createdAtUtc: new Date().toISOString(),
    text
  };
  const frameIndex = safeIndex(bundle.selectedFrame);
  const eventIndex = safeIndex(bundle.selectedEvent);
  if (frameIndex !== null) annotation.frameIndex = frameIndex;
  if (eventIndex !== null) annotation.eventIndex = eventIndex;
  bundle.annotations.push(annotation);
  annotationText.value = "";
  renderAnnotations();
}

function downloadCurrentAnnotations() {
  const payload = {
    schemaVersion: 1,
    annotations: bundle.annotations
  };
  const blob = new Blob([`${JSON.stringify(payload, null, 2)}\n`], {type: "application/json"});
  const url = URL.createObjectURL(blob);
  const link = document.createElement("a");
  link.href = url;
  link.download = "annotations.json";
  link.click();
  window.setTimeout(() => URL.revokeObjectURL(url), 1000);
}

async function readBundle(files) {
  const next = emptyBundle();
  for (const file of Array.from(files)) addFileToMap(file, next);
  const lookup = (path) => findFile(path, next);
  const manifestFile = lookup("manifest.json");
  if (!manifestFile) throw new Error("manifest.json not found");
  next.manifest = await readJsonFile(manifestFile);

  const timelineFile = lookup(next.manifest.timelineFile || "timeline.json");
  if (timelineFile) next.timeline = await readJsonFile(timelineFile);

  const eventsFile = lookup(next.manifest.eventsFile || "events.jsonl");
  if (eventsFile) next.events = parseEvents(await readTextFile(eventsFile));

  const actionsFile = lookup(next.manifest.actionsFile || "actions.json");
  if (actionsFile) {
    const actions = await readJsonFile(actionsFile);
    next.actions = Array.isArray(actions.actions) ? actions.actions : [];
  }

  const annotationsFile = lookup(next.manifest.annotationsFile || "annotations.json");
  if (annotationsFile) {
    const annotations = await readJsonFile(annotationsFile);
    next.annotations = Array.isArray(annotations.annotations) ? annotations.annotations : [];
  }

  const instructionFile = lookup(next.manifest.instructionFile || "instruction.txt");
  const instruction = await readTextFile(instructionFile);
  const transcript = await readTextFile(lookup(next.manifest.media?.transcript));

  const videoKeyframesFile = lookup(next.manifest.media?.videoKeyframes);
  if (videoKeyframesFile) {
    next.videoKeyframes = await readJsonFile(videoKeyframesFile);
  }

  return {next, instruction, transcript};
}

async function loadTeachingBundle(files) {
  const generation = ++bundleGeneration;
  let result;
  try {
    result = await readBundle(files);
  } catch (error) {
    if (generation === bundleGeneration) throw error;
    return;
  }
  if (generation !== bundleGeneration) return;
  pauseFrameSequence();
  for (const url of bundle.frameUrls.values()) URL.revokeObjectURL(url);
  if (bundle.videoUrl) URL.revokeObjectURL(bundle.videoUrl);
  if (bundle.audioUrl) URL.revokeObjectURL(bundle.audioUrl);
  frameImage.removeAttribute("src");
  frameImage.alt = "";
  frameImage.style.display = "none";
  bundle = result.next;
  renderInstruction(result.instruction);
  setVideo(findFile(bundle.manifest.media?.video));
  setAudio(findFile(bundle.manifest.media?.audio));
  ++transcriptGeneration;
  displayTranscript(result.transcript);

  teachTitle.textContent = bundle.manifest.title || "Recorded teaching";
  const videoFrameCount = Array.isArray(bundle.videoKeyframes?.frames) ? bundle.videoKeyframes.frames.length : 0;
  const videoFrameText = videoFrameCount ? `, ${videoFrameCount} video frames` : "";
  teachCounts.textContent = `${bundle.manifest.keyframes?.length || 0} keyframes, ${bundle.actions.length || bundle.events.length} actions, ${bundle.events.length} events${videoFrameText}`;
  renderFrames();
  renderEvents();
  renderAnnotations();
  if ((bundle.manifest.keyframes || []).length > 0) {
    selectFrame(bundle.manifest.keyframes[0].index);
  } else {
    setSelectionLabel();
  }
  status.textContent = "";
}

document.querySelectorAll(".tab").forEach((button) => {
  button.addEventListener("click", () => setView(button.dataset.view));
});

form.addEventListener("submit", (event) => {
  event.preventDefault();
  saveConfig().catch((error) => {
    status.textContent = error.message;
  });
});

save.addEventListener("click", () => {
  saveConfig().catch((error) => {
    status.textContent = error.message;
  });
});

teachFiles.addEventListener("change", () => {
  loadTeachingBundle(teachFiles.files).catch((error) => {
    status.textContent = error.message;
  });
});

teachVideo.addEventListener("change", () => {
  setVideo(teachVideo.files[0] || null);
});

teachAudio.addEventListener("change", () => {
  setAudio(teachAudio.files[0] || null);
});

teachTranscript.addEventListener("change", () => {
  renderTranscript(teachTranscript.files[0] || null).catch((error) => {
    status.textContent = error.message;
  });
});

playFrames.addEventListener("click", () => {
  pauseFrameSequence();
  playFrameSequence(0);
});

pauseFrames.addEventListener("click", pauseFrameSequence);
addAnnotation.addEventListener("click", addCurrentAnnotation);
downloadAnnotations.addEventListener("click", downloadCurrentAnnotations);

loadConfig().catch((error) => {
  status.textContent = error.message;
});
