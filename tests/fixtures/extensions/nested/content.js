var frame = document.createElement("iframe");
frame.src = chrome.runtime.getURL("inner.html");
frame.width = 500;
frame.height = 60;
document.body.appendChild(frame);
