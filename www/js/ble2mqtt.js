const RESTART = '/restart';
const OTA_UPLOAD = '/ota/';
const BLE_DB = '/ble/bonding_db';
const BLE_DEVICES = '/ble/devices';
const BLE_DEVICE = '/ble/device?mac=';
const CONFIG_FILE_PATH = '/fs/config.json';
const LATEST_RELEASE = 'https://github.com/shmuelzon/esp32-ble2mqtt/releases';
const STATUS = '/status';
const REFRESH_INTERVAL_MS = 10000;

/* Characteristic properties, see CHAR_PROP_* in ble.h */
const PROPERTIES = [
    [0x02, 'Read', 'R'],
    [0x08, 'Write', 'W'],
    [0x04, 'Write without response', 'WNR'],
    [0x10, 'Notify', 'N'],
    [0x20, 'Indicate', 'I'],
];

const $ = id => document.getElementById(id);

/* Helpers */
function progress(show = true) {
    $('progress').hidden = !show;
    document.querySelectorAll('button').forEach(b => b.disabled = show);
}

let toastTimer;
function toaster(message) {
    const el = $('message');
    el.innerText = message;
    el.hidden = false;
    clearTimeout(toastTimer);
    toastTimer = setTimeout(() => el.hidden = true, 3000);
}

function escapeHtml(s) {
    return String(s ?? '').replace(/[&<>"']/g, c =>
        ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' })[c]);
}

function formatUptime(s) {
    const d = Math.floor(s / 86400), h = Math.floor(s % 86400 / 3600), m = Math.floor(s % 3600 / 60);
    return d ? `${d}d ${h}h` : h ? `${h}h ${m}m` : `${m}m`;
}

function formatAge(s) {
    if (s < 5) return 'now';
    if (s < 60) return `${s}s ago`;
    if (s < 3600) return `${Math.floor(s / 60)}m ago`;
    return `${Math.floor(s / 3600)}h ago`;
}

function rssiBars(rssi) {
    const bars = rssi >= -60 ? 4 : rssi >= -70 ? 3 : rssi >= -80 ? 2 : rssi >= -90 ? 1 : 0;
    return '<span class="rssi">' + [1, 2, 3, 4].map(i => `<i class="${i <= bars ? 'on' : ''}"></i>`).join('') + '</span>';
}

/* The device handles one HTTP request at a time, don't flood it */
let requestChain = Promise.resolve();
function queuedFetch(url, options) {
    const p = requestChain.then(() => fetch(url, options));
    requestChain = p.catch(() => {});
    return p;
}

function fetchJson(url) {
    return queuedFetch(url, { cache: 'no-store' }).then(response => {
        if (!response.ok) throw new Error('HTTP status ' + response.status);
        return response.json();
    });
}

/* Clipboard API needs a secure context, which a device on the LAN isn't */
function copyText(text) {
    const ta = document.createElement('textarea');
    ta.value = text;
    document.body.appendChild(ta);
    ta.select();
    try {
        document.execCommand('copy');
        toaster('Copied ' + text);
    } catch (e) {
        toaster("Can't copy");
    }
    ta.remove();
}

/* Management */
function restart(ask = false) {
    if (ask && !confirm('Restart the device?'))
        return;
    fetch(RESTART, { method: 'POST' })
        .then(() => window.open('/busy.html', '_self'))
        .catch(err => { toaster("Can't restart"); console.error(err); });
}

function getStatus() {
    return fetchJson(STATUS)
        .then(json => {
            $('software-version').innerText = json.version;
            if (json.hostname) {
                $('hostname').innerText = json.hostname;
                document.title = json.hostname;
            }
            if (json.uptime !== undefined) $('chip-uptime').innerText = 'Up ' + formatUptime(json.uptime);
            if (json.mqtt_connected !== undefined) {
                $('chip-mqtt').innerText = json.mqtt_connected ? 'MQTT connected' : 'MQTT disconnected';
                $('chip-mqtt').className = 'chip ' + (json.mqtt_connected ? 'ok' : 'bad');
            }
            if (json.network === 'wifi' && json.rssi)
                $('chip-rssi').innerText = `WiFi ${json.rssi} dBm, ch ${json.channel}`;
            if (json.free_heap !== undefined) {
                $('chip-memory').innerText = `RAM ${(json.free_heap / 1024).toFixed(0)}K`;
                $('chip-memory').title = `Free heap, minimum since boot: ${(json.min_free_heap / 1024).toFixed(1)}K, ` +
                    `largest block: ${(json.largest_free_block / 1024).toFixed(1)}K`;
            }
        })
        .catch(() => {});
}

function getLatestReleaseInfo() {
    fetch('https://api.github.com/repos/shmuelzon/esp32-ble2mqtt/tags')
        .then(response => response.json())
        .then(json => {
            const release = json[0];
            if (release)
                $('latest-release-id').innerHTML =
                    `latest <a class="link" href="${LATEST_RELEASE}" target="_blank">${escapeHtml(release.name)}</a>`;
        })
        .catch(() => {});
}

function otaStartUpload(type) {
    const file = $(type + '-file').files[0];
    if (!file)
        return;
    progress(true);
    fetch(OTA_UPLOAD + type, {
        method: 'POST',
        headers: { 'Content-Type': 'application/octet-stream' },
        body: file
    })
        .then(res => {
            if (!res.ok) throw new Error(res.statusText);
            toaster('Upload complete');
            window.open('/busy.html', '_self');
        })
        .catch(err => {
            progress(false);
            toaster(`Can't upload ${type}`);
            console.error(err);
        });
}

function openConfigEditor() {
    fetch(CONFIG_FILE_PATH, { cache: 'no-store' })
        .then(response => response.json())
        .then(json => {
            $('config-file').value = JSON.stringify(json, null, 2);
            $('dlg-config').showModal();
        })
        .catch(err => { toaster("Can't download config file"); console.error(err); });
}

function uploadConfigFile() {
    const text = $('config-file').value;
    try {
        JSON.parse(text);
    } catch (e) {
        toaster('Invalid JSON: ' + e.message);
        return;
    }
    progress(true);
    fetch(CONFIG_FILE_PATH, {
        method: 'POST',
        headers: { 'Content-Type': 'application/octet-stream' },
        body: text
    })
        .then(res => {
            if (!res.ok) throw new Error(res.statusText);
            restart();
        })
        .catch(err => { progress(false); toaster("Can't upload config file"); console.error(err); });
}

/* File manager */
let fileManagerPath = '/';
function openFileManager(path) {
    if (!$('dlg-files').open) $('dlg-files').showModal();
    loadFileManager(path);
}

function loadFileManager(path = fileManagerPath) {
    fileManagerPath = path;
    $('file-manager-path').innerText = path;
    fetch('/fs' + path, { cache: 'no-store' })
        .then(response => response.json())
        .then(data => {
            const up = path !== '/' ?
                `<tr><td><span class="link" onclick="loadFileManager('${path.replace(/[^/]*\/$/, '')}')">..</span></td><td></td><td></td></tr>` : '';
            $('file-manager-list').innerHTML = up + data.map(entry => {
                const name = escapeHtml(entry.name);
                if (entry.type === 'directory')
                    return `<tr><td><span class="link" onclick="loadFileManager('${path + name}/')">&#128193; ${name}</span></td><td></td><td></td></tr>`;
                return `<tr><td>${name}</td><td>${entry.size}</td>
                        <td><a href="/fs${path}${name}" target="_blank">Download</a>
                        &nbsp; <span class="link" onclick="deleteFile('${path + name}')">Delete</span></td></tr>`;
            }).join('');
        })
        .catch(err => { toaster(`Can't list ${path}`); console.error(err); });
}

function uploadFile() {
    const file = $('file-manager-file').files[0];
    if (!file)
        return;
    progress(true);
    fetch('/fs' + fileManagerPath + file.name, {
        method: 'POST',
        headers: { 'Content-Type': 'application/octet-stream' },
        body: file
    })
        .then(() => { progress(false); toaster('Uploaded'); loadFileManager(); })
        .catch(err => { progress(false); toaster("Can't upload file"); console.error(err); });
}

function deleteFile(fullName) {
    if (!confirm(`Delete ${fullName}?`))
        return;
    fetch('/fs' + fullName, { method: 'DELETE' })
        .then(() => { toaster('Deleted'); loadFileManager(); })
        .catch(err => { toaster("Can't delete file"); console.error(err); });
}

/* BLE */
function bleClearBonding() {
    if (!confirm('Forget all bonded (paired) devices? They will need to pair again.'))
        return;
    progress(true);
    fetch(BLE_DB, { method: 'DELETE' })
        .then(res => {
            if (!res.ok) throw new Error(res.statusText);
            progress(false);
            toaster('Bonding database cleared');
        })
        .catch(err => { progress(false); toaster("Can't clear bonding database"); console.error(err); });
}

let devices = [];
const expanded = new Set();     /* MACs of expanded devices */
const details = new Map();      /* MAC -> device details (services) */

function deviceMatches(d, kind, filter) {
    if (kind === 'connected' && !d.connected) return false;
    if (kind === 'whitelisted' && !d.whitelisted) return false;
    if (kind === 'broadcasters' && !d.broadcaster) return false;
    if (kind === 'named' && !d.name) return false;
    if (filter && !`${d.name || ''} ${d.mac}`.toLowerCase().includes(filter)) return false;
    return true;
}

function deviceRank(d) {
    return d.connected ? 0 : d.whitelisted ? 1 : d.broadcaster ? 2 : d.name ? 3 : 4;
}

function renderDetails(mac) {
    const info = details.get(mac);
    if (!info)
        return '<div class="muted" style="padding: 8px 0">Loading characteristics...</div>';
    if (info.error)
        return `<div class="muted" style="padding: 8px 0">Couldn't load characteristics (${escapeHtml(info.error)})</div>`;
    if (!info.services.length)
        return '<div class="muted" style="padding: 8px 0">No characteristics discovered (yet)</div>';

    return info.services.map(service => `
        <div class="service">
            <div class="service-title">${escapeHtml(service.name)}
                <span class="mono hide-narrow">${escapeHtml(service.uuid)}</span></div>
            <table class="chars">
                <colgroup><col class="c-name"><col class="c-props"><col class="c-value"><col class="hide-narrow"></colgroup>
                <thead><tr><th>Characteristic</th><th>Properties</th><th>Value</th>
                    <th class="hide-narrow">MQTT topic</th></tr></thead>
                <tbody>${service.characteristics.map(c => {
                    const name = escapeHtml(c.name) + (c.index ? ` <span class="muted">#${c.index}</span>` : '');
                    const props = PROPERTIES.filter(([bit]) => c.properties & bit)
                        .map(([, title, abbr]) => `<span class="badge" title="${title}">${abbr}</span>`).join('');
                    const value = c.value !== null ?
                        `<span class="value mono">${escapeHtml(c.value)}</span> <span class="age">${formatAge(c.age)}</span>` :
                        '<span class="muted">-</span>';
                    const topic = c.topic ?
                        `<span class="topic mono">${escapeHtml(c.topic)}</span><button class="copy" type="button"
                            onclick="event.stopPropagation(); copyText('${escapeHtml(c.topic)}')" title="Copy topic">Copy</button>` :
                        '<span class="muted" title="Excluded by the services/characteristics configuration">Not published</span>';
                    return `<tr class="${c.included ? '' : 'excluded'}">
                        <td>${name}<div class="mono muted hide-narrow">${escapeHtml(c.uuid)}</div></td>
                        <td>${props}</td><td>${value}</td><td class="hide-narrow">${topic}</td></tr>`;
                }).join('')}</tbody>
            </table>
        </div>`).join('');
}

function renderDevices() {
    const filter = $('device-filter').value.trim().toLowerCase();
    const kind = $('device-kind').value;
    const shown = devices.filter(d => deviceMatches(d, kind, filter))
        .sort((a, b) => deviceRank(a) - deviceRank(b) || b.rssi - a.rssi);
    const connected = devices.filter(d => d.connected).length;

    $('device-counts').innerText = `${connected} connected, ${devices.length} seen`;

    if (!shown.length) {
        $('ble-list').innerHTML = `<tr><td colspan="6" class="empty">${devices.length ?
            'No devices match the filter' : 'No devices found yet'}</td></tr>`;
        return;
    }

    $('ble-list').innerHTML = shown.map(d => {
        const open = d.connected && expanded.has(d.mac);
        const badges = [
            d.connected ? '<span class="badge ok">Connected</span>' : '',
            d.whitelisted && !d.connected ? '<span class="badge warn" title="Whitelisted, but not connected">Not connected</span>' : '',
            d.broadcaster ? `<span class="badge accent">${escapeHtml(d.broadcaster)}</span>` : '',
            d.connected && d.characteristics ? `<span class="badge">${d.characteristics} characteristics</span>` : '',
        ].join('');
        const dot = d.connected ? 'connected' : d.whitelisted ? 'whitelisted' : '';
        const row = `<tr class="device${d.connected ? ' expandable' : ''}${open ? ' open' : ''}"
                ${d.connected ? `onclick="toggleDevice('${d.mac}')"` : ''}>
            <td>${d.connected ? '<span class="caret">&#9656;</span>' : ''}</td>
            <td><span class="dot ${dot}"></span><span class="name${d.name ? '' : ' unnamed'}">${escapeHtml(d.name || 'Unnamed')}</span>
                <div class="mono muted show-narrow">${escapeHtml(d.mac)}</div></td>
            <td class="mono hide-narrow">${escapeHtml(d.mac)}</td>
            <td class="hide-narrow">${badges}</td>
            <td class="num">${d.rssi ? d.rssi + ' dBm' + rssiBars(d.rssi) : '<span class="muted">-</span>'}</td>
            <td class="num hide-narrow muted">${d.connected ? '' : formatAge(d.seen)}</td>
        </tr>`;
        return open ? row + `<tr class="details"><td colspan="6">${renderDetails(d.mac)}</td></tr>` : row;
    }).join('');
}

function loadDetails(mac) {
    /* A MAC address doesn't need URL encoding */
    return fetchJson(BLE_DEVICE + mac)
        .then(json => { details.set(mac, json); renderDevices(); })
        .catch(err => {
            /* Keep showing the previous details if we had them */
            if (!details.has(mac) || details.get(mac).error)
                details.set(mac, { error: err.message });
            renderDevices();
            console.error(err);
        });
}

function toggleDevice(mac) {
    if (expanded.has(mac)) {
        expanded.delete(mac);
        renderDevices();
        return;
    }
    expanded.add(mac);
    renderDevices();
    loadDetails(mac);
}

function bleListUpdate() {
    return fetchJson(BLE_DEVICES)
        .then(json => {
            devices = json;
            /* Forget details of devices that disconnected */
            for (const mac of expanded)
                if (!devices.some(d => d.mac === mac && d.connected)) { expanded.delete(mac); details.delete(mac); }
            renderDevices();
            return Promise.all([...expanded].map(loadDetails));
        })
        .catch(err => { toaster("Can't update list of BLE devices"); console.error(err); });
}

function refresh() {
    getStatus();
    return bleListUpdate();
}

let refreshTimer;
function autoRefresh() {
    clearInterval(refreshTimer);
    if ($('auto-refresh').checked)
        refreshTimer = setInterval(() => { if (!document.hidden) refresh(); }, REFRESH_INTERVAL_MS);
}

document.addEventListener('DOMContentLoaded', () => {
    getLatestReleaseInfo();
    refresh();
    autoRefresh();
});
