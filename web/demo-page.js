// The page around the WebAssembly build. It turns the URL's query string into
// the demo's command line, downloads the Khronos sample models the chosen
// scene places (they are not packed into demo.data), and reports progress and
// failures over the canvas.
//
//   index.html?scene=sponza&lights=4&msaa=1&no-ui
//
// Every parameter becomes --name value, or a bare --name when it has no value.
'use strict';

// Same upstream commit as -DVSD_SAMPLE_MODELS and scripts/fetch-sample-model.sh.
const SAMPLE_COMMIT = '90d7ede14c7e280af263824604b427a1ca02cb66';
const SAMPLE_BASE =
    `https://raw.githubusercontent.com/KhronosGroup/glTF-Sample-Assets/${SAMPLE_COMMIT}/Models`;

// Where the scene files say the downloaded models live, relative to the scene.
const MODEL_PREFIX = '../models/gltf/';
const MODEL_DIR = '/assets/models/gltf/';

// The viewpoints the README screenshots were taken from, used when the URL
// does not choose its own.
const PRESETS = {
    'damaged-helmet': {camera: '14,10.5,17', 'look-at': '0,8,0'},
    'flight-helmet': {camera: '30,20,25', 'look-at': '0,13,0'},
    sponza: {camera: '42,9,0', 'look-at': '-40,13,0', exposure: '2.4'},
};

const status = document.getElementById('status');
const statusText = document.getElementById('status-text');
const progress = document.getElementById('progress');
const sceneSelect = document.getElementById('scene');
const logView = document.getElementById('log');

function setStatus(text, fraction) {
    statusText.textContent = text;
    if (fraction === undefined) {
        progress.removeAttribute('value');
    } else {
        progress.value = fraction;
    }
}

function fatal(message) {
    status.hidden = false;
    status.classList.add('failed');
    progress.hidden = true;
    statusText.textContent = message;
}

function log(line) {
    console.log(line);
    logView.textContent += line + '\n';
}

// ------------------------------------------------------------------ options

const params = new URLSearchParams(window.location.search);
const scene = params.get('scene') || 'default';
const options = new Map([['scene', scene]]);
for (const [name, value] of Object.entries(PRESETS[scene] || {})) options.set(name, value);
for (const [name, value] of params) options.set(name, value);

const args = [];
for (const [name, value] of options) {
    args.push('--' + name);
    if (value !== '' && value !== 'true') args.push(value);
}

// ------------------------------------------------------------- the scene list

fetch('scenes/index.json')
    .then((response) => response.json())
    .then((scenes) => {
        for (const entry of scenes) {
            const option = document.createElement('option');
            option.value = entry.file;
            option.textContent = entry.name;
            option.selected = entry.file === scene;
            sceneSelect.append(option);
        }
    })
    .catch(() => {});

sceneSelect.addEventListener('change', () => {
    // A new scene is a new page: its models download before the demo starts.
    // The view options belong to the old scene, so only the scene carries over.
    const url = new URL(window.location.href);
    url.search = '';
    url.searchParams.set('scene', sceneSelect.value);
    window.location.href = url.toString();
});

// ------------------------------------------------------- sample model download

// Every model path a scene file names, wherever it appears.
function modelPaths(node, out = new Set()) {
    if (Array.isArray(node)) {
        node.forEach((child) => modelPaths(child, out));
    } else if (node && typeof node === 'object') {
        for (const [key, value] of Object.entries(node)) {
            if (key === 'model' && typeof value === 'string') out.add(value);
            else modelPaths(value, out);
        }
    }
    return out;
}

// [{url, path}] for one model: a .glb is a single file, a .gltf brings the
// buffers and images it names.
async function modelFiles(relative) {
    const name = relative.slice(MODEL_PREFIX.length);
    if (name.endsWith('.glb')) {
        const model = name.slice(0, -4);
        return [{url: `${SAMPLE_BASE}/${model}/glTF-Binary/${model}.glb`, path: MODEL_DIR + name}];
    }
    const [model, file] = name.split('/');
    const base = `${SAMPLE_BASE}/${model}/glTF/`;
    const response = await fetch(base + file);
    if (!response.ok) throw new Error(`${model}: HTTP ${response.status}`);
    const text = await response.text();
    const gltf = JSON.parse(text);
    const files = [{url: base + file, path: `${MODEL_DIR}${model}/${file}`,
                    bytes: new TextEncoder().encode(text)}];
    for (const entry of [...(gltf.buffers || []), ...(gltf.images || [])]) {
        if (!entry.uri || entry.uri.startsWith('data:')) continue;
        files.push({url: base + entry.uri,
                    path: `${MODEL_DIR}${model}/${decodeURIComponent(entry.uri)}`});
    }
    return files;
}

async function downloadModels() {
    const response = await fetch(`scenes/${encodeURIComponent(scene)}.json`);
    if (!response.ok) return [];  // an unknown scene: the demo itself says so
    const wanted = [...modelPaths(await response.json())]
        .filter((path) => path.startsWith(MODEL_PREFIX));
    if (wanted.length === 0) return [];

    setStatus('Fetching the glTF sample models');
    const files = (await Promise.all(wanted.map(modelFiles))).flat();
    let done = 0;
    let bytes = 0;
    const report = () => setStatus(
        `Downloading the Khronos sample models: ${done} of ${files.length} files, ` +
            `${(bytes / 1048576).toFixed(1)} MB`,
        done / files.length);
    report();

    // A few at a time: Sponza alone is seventy files.
    const queue = files.filter((file) => !file.bytes);
    const worker = async () => {
        while (queue.length > 0) {
            const file = queue.shift();
            const reply = await fetch(file.url);
            if (!reply.ok) throw new Error(`${file.url}: HTTP ${reply.status}`);
            file.bytes = new Uint8Array(await reply.arrayBuffer());
            bytes += file.bytes.length;
            ++done;
            report();
        }
    };
    done = files.length - queue.length;
    await Promise.all(Array.from({length: 6}, worker));
    return files;
}

const modelsReady = downloadModels();

// --------------------------------------------------------- the Emscripten module

if (!window.isSecureContext) {
    // Browsers hide navigator.gpu on plain-HTTP pages other than localhost,
    // which is how a dev server reached over the LAN looks.
    fatal(`WebGPU only runs on secure pages, and ${window.location.origin} is not one. ` +
          'Open the page over HTTPS, or from localhost on the machine serving it.');
} else if (!navigator.gpu) {
    fatal('This browser has no WebGPU. Try a recent Chrome, Edge or Firefox, ' +
          'or Safari 26 or later. On Linux, Chrome may need WebGPU turned on in ' +
          'chrome://flags (#enable-unsafe-webgpu).');
} else {
    window.Module = {
        arguments: args,
        canvas: document.getElementById('canvas'),
        print: log,
        printErr: (line) => { console.warn(line); logView.textContent += line + '\n'; },
        onFatal: fatal,
        onStarted: () => { status.hidden = true; },
        setStatus: (text) => {
            // Emscripten's own progress, while demo.data and demo.wasm arrive.
            const match = text.match(/\((\d+(?:\.\d+)?)\/(\d+)\)/);
            if (match) setStatus('Loading the demo', Number(match[1]) / Number(match[2]));
        },
        preRun: [() => {
            Module.addRunDependency('sample-models');
            modelsReady
                .then((files) => {
                    for (const file of files) {
                        Module.FS.mkdirTree(file.path.slice(0, file.path.lastIndexOf('/')));
                        Module.FS.writeFile(file.path, file.bytes);
                    }
                    setStatus('Building the scene');
                    Module.removeRunDependency('sample-models');
                })
                .catch((error) => fatal(`Could not download the sample models: ${error.message}`));
        }],
    };
    window.addEventListener('error', (event) => fatal(String(event.message)));

    const script = document.createElement('script');
    script.src = 'demo.js';
    document.body.append(script);
}

// The canvas takes the keyboard: WASD should not scroll or type into the picker.
const canvas = document.getElementById('canvas');
canvas.addEventListener('contextmenu', (event) => event.preventDefault());
canvas.addEventListener('pointerdown', () => canvas.focus());
document.getElementById('toggle-log').addEventListener('click', () => {
    logView.hidden = !logView.hidden;
});
