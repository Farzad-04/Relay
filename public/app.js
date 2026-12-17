"use strict";

const stateLight = document.querySelector("#state-light");
const serverState = document.querySelector("#server-state");
const requestForm = document.querySelector("#request-form");
const methodSelect = document.querySelector("#method");
const pathInput = document.querySelector("#path");
const responseSummary = document.querySelector("#response-summary");
const responseBody = document.querySelector("#response-body");
const responseType = document.querySelector("#response-type b");
const responseSize = document.querySelector("#response-size b");
const benchmarkButton = document.querySelector("#benchmark-button");
const benchmarkCount = document.querySelector("#request-count");
const benchmarkConcurrency = document.querySelector("#concurrency");
const benchmarkThroughput = document.querySelector("#benchmark-throughput");
const benchmarkLatency = document.querySelector("#benchmark-latency");
const benchmarkSuccess = document.querySelector("#benchmark-success");
const benchmarkNote = document.querySelector("#benchmark-note");

function setServerState(online) {
  stateLight.classList.toggle("is-offline", !online);
  serverState.textContent = online ? "Server reachable" : "Server unreachable";
}

function setSummary(text, kind) {
  responseSummary.textContent = text;
  responseSummary.dataset.kind = kind || "";
}

function safeRequestUrl(path) {
  const url = new URL(path, window.location.origin);
  if (url.origin !== window.location.origin || !url.pathname.startsWith("/")) {
    throw new Error("Use a path on this server, such as / or /missing.txt.");
  }
  return url;
}

async function sendRequest(method, path) {
  const url = safeRequestUrl(path);
  const started = performance.now();
  const response = await fetch(url, {
    method,
    cache: "no-store",
    credentials: "same-origin",
  });
  const body = method === "HEAD" ? new ArrayBuffer(0) : await response.arrayBuffer();
  return {
    status: response.status,
    statusText: response.statusText,
    contentType: response.headers.get("content-type") || "unknown",
    bytes: body.byteLength,
    elapsed: performance.now() - started,
    preview: new TextDecoder().decode(body.slice(0, 4096)),
  };
}

function showRequest(result, method, path) {
  const ok = result.status >= 200 && result.status < 400;
  setServerState(true);
  setSummary(`${result.status} ${result.statusText} · ${result.elapsed.toFixed(1)} ms`, ok ? "success" : "error");
  responseType.textContent = result.contentType;
  responseSize.textContent = `${result.bytes.toLocaleString()} B`;
  if (method === "HEAD") {
    responseBody.textContent = `HEAD ${path}\n\n${result.status} ${result.statusText}\nNo response body (as expected).`;
  } else {
    responseBody.textContent = result.preview || "(empty response body)";
    if (result.bytes > 4096) {
      responseBody.textContent += "\n\n… preview truncated at 4 KB";
    }
  }
}

requestForm.addEventListener("submit", async (event) => {
  event.preventDefault();
  const button = requestForm.querySelector("button");
  const method = methodSelect.value;
  const path = pathInput.value.trim() || "/";
  button.disabled = true;
  setSummary("Request in progress…", "");
  try {
    const result = await sendRequest(method, path);
    showRequest(result, method, path);
  } catch (error) {
    setServerState(false);
    setSummary("Request failed", "error");
    responseType.textContent = "—";
    responseSize.textContent = "—";
    responseBody.textContent = error instanceof TypeError
      ? "Could not reach the server. Check that it is running and reload this page."
      : error.message;
  } finally {
    button.disabled = false;
  }
});

async function runBenchmark(total, concurrency) {
  let nextRequest = 0;
  let successes = 0;
  let failures = 0;
  const started = performance.now();
  const workers = Array.from({ length: concurrency }, async () => {
    while (true) {
      const requestNumber = nextRequest++;
      if (requestNumber >= total) {
        return;
      }
      try {
        const result = await sendRequest("GET", "/");
        if (result.status >= 200 && result.status < 400) {
          successes++;
        } else {
          failures++;
        }
      } catch {
        failures++;
      }
      benchmarkSuccess.textContent = `${successes} / ${successes + failures}`;
    }
  });
  await Promise.all(workers);
  const elapsed = (performance.now() - started) / 1000;
  const throughput = elapsed > 0 ? total / elapsed : 0;
  benchmarkThroughput.textContent = throughput.toFixed(1);
  benchmarkLatency.textContent = `${elapsed.toFixed(2)} s`;
  benchmarkSuccess.textContent = `${successes} / ${total}`;
  benchmarkNote.textContent = failures
    ? `${failures} request(s) failed. Browser throttling and network overhead affect these results.`
    : "All requests completed. Browser throttling and network overhead affect these results.";
  setServerState(successes > 0);
}

benchmarkButton.addEventListener("click", async () => {
  const total = Number(benchmarkCount.value);
  const concurrency = Number(benchmarkConcurrency.value);
  benchmarkButton.disabled = true;
  benchmarkButton.firstChild.textContent = "Running… ";
  benchmarkThroughput.textContent = "…";
  benchmarkLatency.textContent = "…";
  benchmarkSuccess.textContent = `0 / ${total}`;
  benchmarkNote.textContent = `Sending ${total} requests with up to ${concurrency} in flight.`;
  try {
    await runBenchmark(total, concurrency);
  } finally {
    benchmarkButton.disabled = false;
    benchmarkButton.firstChild.textContent = "Run check ";
  }
});

sendRequest("HEAD", "/")
  .then(() => setServerState(true))
  .catch(() => setServerState(false));
