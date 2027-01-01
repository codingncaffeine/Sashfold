// What it heard of the computer's use, for the popup to read.
var heard = [];
chrome.idle.onStateChanged.addListener(function (state) { heard.push(state); });
chrome.runtime.onMessage.addListener(function (message, sender, reply) { reply(heard.splice(0).join(" ")); });
