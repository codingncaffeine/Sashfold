// The popup hears of changes the background makes.
chrome.storage.onChanged.addListener(function (changes, area) {
    console.log("popup heard:" + area + ":" + Object.keys(changes).join(","));
});

// Its button counts the presses on it.
let taps = 0;
document.getElementById("tap").addEventListener("click", function () {
    ++taps;
    document.getElementById("count").textContent = String(taps);
    console.log("popup tapped:" + taps);
});
