// Resolve caller-provided asset sources on the module owner. Emscripten's
// callHandler protocol dispatches requests from composition and export workers.
if (ENVIRONMENT_IS_PTHREAD) {
    Module['resolveAssetRequest'] = function(url, context) {
        const {port1, port2} = new MessageChannel();
        return new Promise((resolve, reject) => {
            port1.onmessage = ({data}) => {
                port1.close();
                if (data.error !== undefined) reject(new Error(data.error));
                else resolve(data.source);
            };
            const message = {cmd: 'callHandler', handler: 'replyToAssetRequest', args: [url, context, port2]};
            try {
                if (ENVIRONMENT_IS_NODE) require('node:worker_threads').parentPort.postMessage(message, [port2]);
                else postMessage(message, [port2]);
            } catch (error) {
                port1.close();
                port2.close();
                reject(error);
            }
        });
    };
} else {
    const exportUrlModifiers = new Map();
    Module['registerExportUrlModifier'] = function(id, modifier) {
        exportUrlModifiers.set(id, modifier);
        return () => exportUrlModifiers.delete(id);
    };
    Module['resolveAssetRequest'] = async function(url, {exportId, ...context}) {
        const modifier = exportUrlModifiers.get(exportId);
        let source = modifier ? await modifier(url, context) : undefined;
        if (source == null) source = await Module['urlModifier']?.(url, context);
        if (typeof source === 'string') {
            // In Node, object URLs are scoped to the thread that created them.
            // Read them here so a caller can use the same Blob URL for every request.
            if (source.startsWith('blob:')) {
                const response = await fetch(source);
                if (!response.ok) throw new Error('Could not read the asset object URL: ' + response.status);
                return response.arrayBuffer();
            }
            return source;
        }
        if (source == null || source instanceof ArrayBuffer) return source;
        if (typeof source.getFile === 'function') source = await source.getFile();
        else if (typeof source.file === 'function') {
            const entry = source;
            source = await new Promise((resolve, reject) => entry.file(resolve, reject));
        }
        if (typeof source?.arrayBuffer === 'function') return source.arrayBuffer();
        throw new TypeError('An asset URL modifier must return a URL, an ArrayBuffer, a Blob or a file.');
    };
    Module['replyToAssetRequest'] = async function(url, context, port) {
        try {
            const source = await Module['resolveAssetRequest'](url, context);
            port.postMessage({source});
        } catch (error) {
            port.postMessage({error: String(error?.message ?? error)});
        } finally {
            port.close();
        }
    };
}
