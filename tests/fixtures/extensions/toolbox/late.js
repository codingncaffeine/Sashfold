document.documentElement.dataset.late = "ran";
console.log("late ran, own api " + typeof chrome.storage + " (end)");
chrome.runtime.sendMessage({ hello: "late" }).then(answer => console.log("late heard " + answer + " (end)"));
