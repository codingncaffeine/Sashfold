onmessage = async ({ data: file }) => {
    try {
        const root = await navigator.storage.getDirectory();
        const folder = await root.getDirectoryHandle("Notes: a|b?");
        const same = await file.isSameEntry(await folder.getFileHandle("visits.txt"));
        // A worker writes with a stream too, here one that is given up.
        const stream = await file.createWritable();
        await stream.write("nothing");
        await stream.abort();
        const read = await (await file.getFile()).text();
        const own = await root.getFileHandle("worker.bin", { create: true });
        const access = await own.createSyncAccessHandle();
        access.write(new Uint8Array([access.getSize() + 1]), { at: access.getSize() });
        const bytes = new Uint8Array(access.getSize());
        access.read(bytes, { at: 0 });
        access.close();
        postMessage({ read, same, visits: bytes.join("") });
    } catch (error) {
        postMessage({ read: `${error}` });
    }
};
