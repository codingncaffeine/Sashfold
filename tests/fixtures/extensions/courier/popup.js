// Read once and with no check, as the popups made this way do.
const worker = navigator.serviceWorker.controller;
shown.textContent = given.word;
console.log("given:" + given.word + " " + given.installed + " " + late);
navigator.serviceWorker.ready.then(ready => console.log("ready:" + (ready.active === worker) + " " + worker.state));
navigator.serviceWorker.onmessage = event => console.log("told:" + JSON.stringify(event.data) + " " + (event.source === worker));
