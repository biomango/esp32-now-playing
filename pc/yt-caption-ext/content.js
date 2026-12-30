(() => {
  let lastText = "";
  let lastSentAt = 0;
  let timer = null;
  let stopped = false;

  function cleanText(raw) {
    return String(raw || "")
      .replace(/[ \t\r\f\v]+/g, " ")
      .replace(/ *\n */g, "\n")
      .replace(/\n{2,}/g, "\n")
      .trim();
  }

  function readCaption() {
    const container = document.querySelector(".ytp-caption-window-container");
    if (!container) return "";

    const visualLines = container.querySelectorAll(".caption-visual-line");
    if (visualLines.length > 0) {
      const lines = [];
      for (const line of visualLines) {
        const segs = line.querySelectorAll(".ytp-caption-segment");
        const txt = segs.length > 0
          ? Array.from(segs).map((s) => s.textContent || "").join("")
          : (line.textContent || "");
        const cleaned = cleanText(txt).replace(/\n/g, " ");
        if (cleaned) lines.push(cleaned);
      }
      if (lines.length > 0) return cleanText(lines.join("\n"));
    }

    const segs = container.querySelectorAll(".ytp-caption-segment");
    if (segs.length > 0) {
      const txt = Array.from(segs).map((s) => s.textContent || "").join(" ");
      return cleanText(txt);
    }
    return "";
  }

  function sendCaption(text, force) {
    if (stopped) return;
    const now = Date.now();
    if (!force && text === lastText && (!text || now - lastSentAt < 1500)) {
      return;
    }
    lastText = text;
    lastSentAt = now;
    try {
      const res = chrome.runtime.sendMessage({ type: "caption", text });
      if (res && typeof res.catch === "function") {
        res.catch(() => {});
      }
    } catch (_err) {
      // Extension context invalidated after reload/update
      stopped = true;
    }
  }

  function poll(force) {
    sendCaption(readCaption(), Boolean(force));
  }

  function schedulePoll() {
    if (stopped || timer !== null) return;
    timer = setTimeout(() => {
      timer = null;
      poll(false);
    }, 50);
  }

  const observer = new MutationObserver(schedulePoll);
  if (document.body) {
    observer.observe(document.body, {
      childList: true,
      subtree: true,
      characterData: true,
    });
  }

  setInterval(() => poll(false), 250);
  window.addEventListener("pagehide", () => sendCaption("", true));
  window.addEventListener("beforeunload", () => sendCaption("", true));
  poll(true);
})();
