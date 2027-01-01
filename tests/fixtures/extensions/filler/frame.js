let count = 0;
document.querySelector("button").addEventListener("click", event => {
    if (event.isTrusted)
        parent.postMessage(++count, "*");
});
