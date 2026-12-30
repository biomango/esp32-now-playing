chrome.runtime.onMessage.addListener((msg) => {
  if (!msg || msg.type !== "caption") return;
  fetch("http://127.0.0.1:5680/caption", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ text: String(msg.text || "") }),
  }).catch(() => {});
});
