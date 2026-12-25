const MAP_CENTER = [50.4501, 30.5234];
const MAP_ZOOM = 18;
const DEFAULT_RADIUS = 7;
const MAX_LOG_ENTRIES = 50;
const TRANSPARENT_TILE = 'data:image/gif;base64,R0lGODlhAQABAIAAAAAAAP///yH5BAEAAAAALAAAAAABAAEAAAIBRAA7';

const VALID_AUTH_HASHES = [
    'ff90ebf765afca16',
    '5f313254c28ae150'
];

const DEFAULT_NODES = {
    1: { name: "SENSOR-01", coords: [50.45025, 30.52315], radius: 7 },
    2: { name: "SENSOR-02", coords: [50.45010, 30.52340], radius: 7 },
    3: { name: "SENSOR-03", coords: [50.44995, 30.52365], radius: 7 }
};

let NODES_CONFIG = loadNodesFromStorage();
let savedLogs = loadLogsFromStorage();
let isAuthenticated = false;
let activeSocket = null;
let reconnectTimer = null;
let isWsOnline = false;
let hasLoggedOffline = false;
let unmappedAlarmTimer = null;
let unmappedAlarmLevel = null; // null | 'warning' | 'critical'
let soundTimers = [];

const FLAG_SEISMIC = 1 << 0;
const FLAG_RADAR   = 1 << 1;
const FLAG_METAL   = 1 << 2;
const FLAG_TAMPER  = 1 << 3;
const FLAG_VEHICLE = 1 << 4;

const MSG_HEARTBEAT = 1;
const MSG_ALARM     = 2;
const MSG_TAMPER    = 3;

const savedView = loadMapViewFromStorage();
const map = L.map('map', {
    center: savedView.center,
    zoom: savedView.zoom,
    zoomControl: false
});

const HybridTacticalLayer = L.TileLayer.extend({
    createTile: function (coords, done) {
        const tile = document.createElement('img');
        tile.alt = '';
        tile.setAttribute('role', 'presentation');
        const z = this._getZoomForUrl();
        const maxTile = Math.pow(2, z);
        if (coords.y < 0 || coords.y >= maxTile) {
            tile.onload = () => done(null, tile);
            tile.src = TRANSPARENT_TILE;
            return tile;
        }
        const x = ((coords.x % maxTile) + maxTile) % maxTile;
        const localUrl = `static/tiles/${z}/${x}/${coords.y}.png`;
        const remoteUrl = `https://server.arcgisonline.com/ArcGIS/rest/services/World_Street_Map/MapServer/tile/${z}/${coords.y}/${x}`;
        let stage = 0;

        tile.onload = () => {
            done(null, tile);
        };
        tile.onerror = () => {
            if (stage === 0) {
                stage = 1;
                tile.src = remoteUrl;
            } else if (stage === 1) {
                stage = 2;
                tile.src = TRANSPARENT_TILE;
            } else {
                done(null, tile);
            }
        };
        tile.src = localUrl;
        return tile;
    }
});

new HybridTacticalLayer('', {
    maxNativeZoom: 18,
    maxZoom: 19,
    minZoom: 1,
    attribution: 'CORDON GIS (Offline + Esri)'
}).addTo(map);

const nodeMarkers = {};
let isPlacementMode = false;
let recentTriggers = [];
let vectorLayers = [];
let vectorResetTimer = null;
let simCursorIndex = 0;
let pendingDeleteNodeId = null;
const ALARM_DURATION_MS = 30 * 60 * 1000;

const statusBadge     = document.getElementById('system-status');
const eventDesc       = document.getElementById('event-desc');
const eventLog        = document.getElementById('event-log');
const btnAddSensor    = document.getElementById('btn-add-sensor');
const btnDeployCoords = document.getElementById('btn-deploy-coords');
const btnClearNodes   = document.getElementById('btn-clear-sensors');
const btnLock         = document.getElementById('btn-lock');
const inputNodeId     = document.getElementById('input-node-id');
const inputLat        = document.getElementById('input-lat');
const inputLng        = document.getElementById('input-lng');
const inputRad        = document.getElementById('input-rad');
const mapContainer    = document.getElementById('map');

const authOverlay     = document.getElementById('auth-overlay');
const authForm        = document.getElementById('auth-form');
const authLoginInput  = document.getElementById('auth-login');
const authPassInput   = document.getElementById('auth-password');
const authErrorBox    = document.getElementById('auth-error');

const wipeOverlay     = document.getElementById('wipe-overlay');
const wipeTitle       = document.getElementById('wipe-title');
const wipeSubtitle    = document.getElementById('wipe-subtitle');
const wipeForm        = document.getElementById('wipe-form');
const wipeInput       = document.getElementById('wipe-input');
const wipeErrorBox    = document.getElementById('wipe-error');
const btnWipeCancel   = document.getElementById('btn-wipe-cancel');
const btnWipeSubmit   = document.getElementById('btn-wipe-submit');

inputLat.value = savedView.center[0].toFixed(5);
inputLng.value = savedView.center[1].toFixed(5);

function escapeHtml(value) {
    return String(value ?? '')
        .replace(/&/g, '&amp;')
        .replace(/</g, '&lt;')
        .replace(/>/g, '&gt;')
        .replace(/"/g, '&quot;')
        .replace(/'/g, '&#39;');
}

function isValidNodeRecord(node) {
    return (
        node &&
        typeof node === 'object' &&
        Array.isArray(node.coords) &&
        node.coords.length === 2 &&
        Number.isFinite(Number(node.coords[0])) &&
        Number.isFinite(Number(node.coords[1]))
    );
}

function loadNodesFromStorage() {
    try {
        const saved = localStorage.getItem('cordon_saved_nodes');
        if (saved) {
            const parsed = JSON.parse(saved);
            if (parsed && typeof parsed === 'object' && !Array.isArray(parsed)) {
                const clean = {};
                for (const [k, v] of Object.entries(parsed)) {
                    if (isValidNodeRecord(v)) {
                        clean[k] = {
                            name: String(v.name || `SENSOR-${String(k).padStart(2, '0')}`),
                            coords: [Number(v.coords[0]), Number(v.coords[1])],
                            radius: Number.isFinite(Number(v.radius)) ? Number(v.radius) : DEFAULT_RADIUS
                        };
                    }
                }
                return clean;
            }
        }
    } catch (e) {}
    return JSON.parse(JSON.stringify(DEFAULT_NODES));
}

function saveNodesToStorage() {
    try {
        localStorage.setItem('cordon_saved_nodes', JSON.stringify(NODES_CONFIG));
    } catch (e) {}
    syncStateToBridge();
}

function loadLogsFromStorage() {
    try {
        const saved = localStorage.getItem('cordon_saved_logs');
        if (saved) {
            const parsed = JSON.parse(saved);
            if (Array.isArray(parsed)) {
                return parsed.slice(0, MAX_LOG_ENTRIES);
            }
        }
    } catch (e) {}
    return [];
}

function saveLogsToStorage() {
    try {
        if (savedLogs.length > MAX_LOG_ENTRIES) {
            savedLogs = savedLogs.slice(0, MAX_LOG_ENTRIES);
        }
        localStorage.setItem('cordon_saved_logs', JSON.stringify(savedLogs));
    } catch (e) {}
}

function loadMapViewFromStorage() {
    try {
        const saved = localStorage.getItem('cordon_saved_view');
        if (saved) {
            const parsed = JSON.parse(saved);
            if (
                parsed &&
                Array.isArray(parsed.center) &&
                parsed.center.length === 2 &&
                Number.isFinite(Number(parsed.center[0])) &&
                Number.isFinite(Number(parsed.center[1])) &&
                Number.isFinite(Number(parsed.zoom))
            ) {
                return {
                    center: [Number(parsed.center[0]), Number(parsed.center[1])],
                    zoom: Number(parsed.zoom)
                };
            }
        }
    } catch (e) {}
    return { center: MAP_CENTER.slice(), zoom: MAP_ZOOM };
}

function saveMapViewToStorage() {
    try {
        const center = map.getCenter();
        const view = { center: [center.lat, center.lng], zoom: map.getZoom() };
        localStorage.setItem('cordon_saved_view', JSON.stringify(view));
    } catch (e) {}
}

map.on('moveend', () => {
    if (isAuthenticated) {
        saveMapViewToStorage();
    }
});

function syncStateToBridge() {
    if (activeSocket && activeSocket.readyState === WebSocket.OPEN) {
        try {
            activeSocket.send(JSON.stringify({
                cmd: 'save_state',
                nodes: NODES_CONFIG
            }));
        } catch (e) {}
    }
}

function computeAuthHash(login, pass) {
    const str = `SALT_CRD_${login.trim().toLowerCase()}::${pass}_2026`;
    let h1 = 0xdeadbeef | 0;
    let h2 = 0x41c6ce57 | 0;
    for (let i = 0; i < str.length; i++) {
        const ch = str.charCodeAt(i);
        h1 = Math.imul(h1 ^ ch, 2654435761);
        h2 = Math.imul(h2 ^ ch, 1597334677);
    }
    h1 = Math.imul(h1 ^ (h1 >>> 16), 2246822507) ^ Math.imul(h2 ^ (h2 >>> 13), 3266489909);
    h2 = Math.imul(h2 ^ (h2 >>> 16), 2246822507) ^ Math.imul(h1 ^ (h1 >>> 13), 3266489909);
    return (h2 >>> 0).toString(16).padStart(8, '0') + (h1 >>> 0).toString(16).padStart(8, '0');
}

function refreshGlobalStatusBadge() {
    if (!isAuthenticated) {
        statusBadge.textContent = 'LOCKED';
        statusBadge.classList.remove('status-alarm');
        return;
    }

    let highestAlarm = unmappedAlarmLevel;
    for (const markerObj of Object.values(nodeMarkers)) {
        if (markerObj.alarmLevel === 'critical') {
            highestAlarm = 'critical';
            break;
        }
        if (markerObj.alarmLevel === 'warning' && highestAlarm !== 'critical') {
            highestAlarm = 'warning';
        }
    }

    if (highestAlarm === 'critical') {
        statusBadge.textContent = 'ALARM // BREACH';
        statusBadge.classList.add('status-alarm');
    } else if (highestAlarm === 'warning') {
        statusBadge.textContent = 'WARNING';
        statusBadge.classList.add('status-alarm');
    } else if (!isWsOnline) {
        statusBadge.textContent = 'OFFLINE';
        statusBadge.classList.remove('status-alarm');
    } else {
        statusBadge.textContent = 'MONITORING';
        statusBadge.classList.remove('status-alarm');
    }
}

function clearSoundTimers() {
    for (const t of soundTimers) {
        clearTimeout(t);
    }
    soundTimers = [];
}

function clearVectorLayers() {
    if (vectorResetTimer) {
        clearTimeout(vectorResetTimer);
        vectorResetTimer = null;
    }
    for (const layer of vectorLayers) {
        map.removeLayer(layer);
    }
    vectorLayers = [];
}

function clearMapLayersOnly() {
    clearVectorLayers();
    recentTriggers = [];
    if (unmappedAlarmTimer) {
        clearTimeout(unmappedAlarmTimer);
        unmappedAlarmTimer = null;
    }
    unmappedAlarmLevel = null;

    for (const id of Object.keys(nodeMarkers)) {
        if (nodeMarkers[id].resetTimer) {
            clearTimeout(nodeMarkers[id].resetTimer);
        }
        map.removeLayer(nodeMarkers[id].zone);
        map.removeLayer(nodeMarkers[id].dot);
        delete nodeMarkers[id];
    }
}

function createLogElement(timeStr, text, color) {
    const entry = document.createElement('div');
    entry.style.color = color || '#8899a6';
    entry.style.marginBottom = '4px';
    entry.style.borderBottom = '1px solid #141a24';
    entry.style.paddingBottom = '2px';

    const timeSpan = document.createElement('span');
    timeSpan.style.color = '#4a90e2';
    timeSpan.textContent = `[${timeStr}] `;
    entry.appendChild(timeSpan);
    entry.appendChild(document.createTextNode(String(text ?? '')));
    return entry;
}

function restoreSavedLogsToDOM() {
    eventLog.innerHTML = '';
    for (let i = savedLogs.length - 1; i >= 0; i--) {
        const item = savedLogs[i];
        eventLog.prepend(createLogElement(item.time || '--:--:--', item.text || '', item.color));
    }
}

function unlockTerminal(operatorName) {
    isAuthenticated = true;
    authErrorBox.style.display = 'none';
    authOverlay.classList.add('hidden');

    NODES_CONFIG = loadNodesFromStorage();
    savedLogs = loadLogsFromStorage();
    restoreSavedLogsToDOM();
    renderAllNodes();
    refreshGlobalStatusBadge();

    if (operatorName) {
        addLogEntry(`Operator [${operatorName.toUpperCase()}] authenticated`, '#00ff66');
    }
    connectWebSocket();
}

function lockTerminal() {
    isAuthenticated = false;
    isWsOnline = false;
    hasLoggedOffline = false;
    sessionStorage.removeItem('cordon_auth_ok');
    setPlacementMode(false);
    closeWipeModal();
    clearSoundTimers();
    clearMapLayersOnly();
    eventLog.innerHTML = '';
    eventDesc.textContent = 'Terminal locked';
    refreshGlobalStatusBadge();

    if (reconnectTimer) {
        clearTimeout(reconnectTimer);
        reconnectTimer = null;
    }
    if (activeSocket) {
        activeSocket.onclose = null;
        activeSocket.onerror = null;
        activeSocket.onmessage = null;
        activeSocket.close();
        activeSocket = null;
    }

    authLoginInput.value = '';
    authPassInput.value = '';
    authErrorBox.style.display = 'none';
    authOverlay.classList.remove('hidden');
    authLoginInput.focus();
}

authForm.addEventListener('submit', (e) => {
    e.preventDefault();
    const login = authLoginInput.value;
    const pass  = authPassInput.value;
    const digest = computeAuthHash(login, pass);

    if (VALID_AUTH_HASHES.includes(digest)) {
        sessionStorage.setItem('cordon_auth_ok', login.trim());
        playTacticalBeep(1040, 120, 'sine');
        unlockTerminal(login.trim());
    } else {
        authErrorBox.style.display = 'block';
        authPassInput.value = '';
        playTacticalBeep(240, 300, 'sawtooth');
    }
});

btnLock.addEventListener('click', () => {
    lockTerminal();
});

if (sessionStorage.getItem('cordon_auth_ok')) {
    unlockTerminal(null);
}

function getNextSensorId() {
    let id = 1;
    while (NODES_CONFIG[id] || NODES_CONFIG[String(id)]) {
        id++;
    }
    return id;
}

function getRequestedSensorId() {
    const raw = inputNodeId ? inputNodeId.value.trim() : '';
    if (raw === '') {
        return getNextSensorId();
    }
    const parsed = Number(raw);
    if (!Number.isInteger(parsed) || parsed < 1 || parsed > 254) {
        return null;
    }
    return parsed;
}

function getValidatedRadius() {
    let r = parseFloat(inputRad.value);
    if (isNaN(r)) r = DEFAULT_RADIUS;
    if (r < 5) r = 5;
    if (r > 10) r = 10;
    inputRad.value = r;
    return r;
}

function openDeleteAuthModal(targetNodeId = null) {
    if (!isAuthenticated) return;
    pendingDeleteNodeId = targetNodeId;
    if (targetNodeId !== null) {
        const cfg = NODES_CONFIG[targetNodeId] || NODES_CONFIG[String(targetNodeId)];
        const nodeName = cfg ? cfg.name : `NODE-${targetNodeId}`;
        if (wipeTitle) wipeTitle.textContent = 'WARNING // SENSOR REMOVAL';
        if (wipeSubtitle) wipeSubtitle.textContent = `CONFIRM DELETION OF ${nodeName}`;
        if (btnWipeSubmit) btnWipeSubmit.textContent = 'REMOVE SENSOR';
    } else {
        if (wipeTitle) wipeTitle.textContent = 'WARNING // PERIMETER WIPE';
        if (wipeSubtitle) wipeSubtitle.textContent = 'CONFIRM DELETION OF ALL DEPLOYED SENSORS';
        if (btnWipeSubmit) btnWipeSubmit.textContent = 'EXECUTE WIPE';
    }
    wipeInput.value = '';
    wipeErrorBox.style.display = 'none';
    wipeOverlay.classList.remove('hidden');
    wipeInput.focus();
}

function buildPopupHtml(id, node, state) {
    const safeName = escapeHtml(node.name);
    const safeId = escapeHtml(id);
    const radius = Number(node.radius || DEFAULT_RADIUS);
    const latStr = Number(node.coords[0]).toFixed(5);
    const lngStr = Number(node.coords[1]).toFixed(5);
    const statusText = escapeHtml(state.statusText || 'STANDBY');
    const statusColor = escapeHtml(state.statusColor || '#00ff66');
    const batText = escapeHtml(state.batText ?? '--');
    const rssiLine = state.rssiText !== null && state.rssiText !== undefined
        ? `RSSI: ${escapeHtml(state.rssiText)} dBm<br>`
        : '';

    return `
        <div style="font-family: monospace; font-size: 12px;">
            <b>${safeName}</b><br>
            ID: #${safeId} | Radius: ${radius}m<br>
            Coords: ${latStr}, ${lngStr}<br>
            Status: <span style="color:${statusColor}; font-weight:bold;">${statusText}</span><br>
            BAT: ${batText} V<br>
            ${rssiLine}
            <span style="color:#8899a6; font-size:10px;">(Right-click to remove [Auth req.])</span>
        </div>
    `;
}

function updateSensorPopup(id, partialState = {}) {
    const markerObj = nodeMarkers[id] || nodeMarkers[String(id)];
    const node = NODES_CONFIG[id] || NODES_CONFIG[String(id)];
    if (!markerObj || !node) return;

    Object.assign(markerObj.popupState, partialState);
    const html = buildPopupHtml(id, node, markerObj.popupState);
    markerObj.dot.setPopupContent(html);
    markerObj.zone.setPopupContent(html);
}

function renderSensorNode(id, node) {
    const key = String(id);
    if (nodeMarkers[key]) {
        if (nodeMarkers[key].resetTimer) {
            clearTimeout(nodeMarkers[key].resetTimer);
        }
        map.removeLayer(nodeMarkers[key].zone);
        map.removeLayer(nodeMarkers[key].dot);
        delete nodeMarkers[key];
    }

    const radius = Number(node.radius || DEFAULT_RADIUS);
    const coords = [Number(node.coords[0]), Number(node.coords[1])];

    const zoneCircle = L.circle(coords, {
        color: '#00ff66',
        fillColor: '#00ff66',
        fillOpacity: 0.18,
        weight: 1.5,
        radius: radius
    }).addTo(map);

    const centerDot = L.circleMarker(coords, {
        radius: 5,
        color: '#ffffff',
        fillColor: '#00ff66',
        fillOpacity: 1,
        weight: 2
    }).addTo(map);

    const initialPopupState = {
        statusText: 'STANDBY',
        statusColor: '#00ff66',
        batText: '--',
        rssiText: null
    };
    const popupHtml = buildPopupHtml(id, node, initialPopupState);
    centerDot.bindPopup(popupHtml);
    zoneCircle.bindPopup(popupHtml);

    const onRightClick = (e) => {
        if (e.originalEvent) {
            L.DomEvent.preventDefault(e.originalEvent);
        }
        L.DomEvent.stopPropagation(e);
        openDeleteAuthModal(Number(id));
    };

    centerDot.on('contextmenu', onRightClick);
    zoneCircle.on('contextmenu', onRightClick);

    nodeMarkers[key] = {
        zone: zoneCircle,
        dot: centerDot,
        resetTimer: null,
        alarmLevel: null,
        popupState: initialPopupState
    };
}

function createSensorAt(lat, lng) {
    if (!isAuthenticated) return;
    const newId = getRequestedSensorId();
    if (newId === null) {
        addLogEntry('Invalid Node ID (must be integer 1..254)', '#ff3333');
        return;
    }

    const paddedId = String(newId).padStart(2, '0');
    const radius = getValidatedRadius();
    const coords = [lat, lng];
    const isUpdate = Boolean(NODES_CONFIG[newId] || NODES_CONFIG[String(newId)]);

    const newNode = {
        name: `SENSOR-${paddedId}`,
        coords: coords,
        radius: radius
    };

    NODES_CONFIG[String(newId)] = newNode;
    saveNodesToStorage();
    renderSensorNode(newId, newNode);
    if (inputNodeId) inputNodeId.value = '';

    // Refresh any active triggers & global alarm badge if an existing node was moved/replaced
    for (const t of recentTriggers) {
        if (String(t.id) === String(newId)) {
            t.coords = coords.slice();
            t.name = newNode.name;
        }
    }
    redrawVectorsFromTriggers();
    refreshGlobalStatusBadge();

    addLogEntry(
        `${isUpdate ? 'Updated' : 'Deployed'} ${newNode.name} (R=${radius}m) at [${lat.toFixed(5)}, ${lng.toFixed(5)}]`,
        '#00ff66'
    );
}

function removeSensorNode(id) {
    if (!isAuthenticated) return;
    const key = String(id);
    const markerObj = nodeMarkers[key];
    if (markerObj) {
        if (markerObj.resetTimer) {
            clearTimeout(markerObj.resetTimer);
        }
        map.removeLayer(markerObj.zone);
        map.removeLayer(markerObj.dot);
        delete nodeMarkers[key];
    }
    const cfg = NODES_CONFIG[key] || NODES_CONFIG[id];
    const name = cfg ? cfg.name : `NODE-${id}`;
    delete NODES_CONFIG[key];
    delete NODES_CONFIG[id];
    saveNodesToStorage();
    refreshGlobalStatusBadge();
    addLogEntry(`${name} removed from map`, '#8899a6');
}

function renderAllNodes() {
    clearMapLayersOnly();
    for (const [id, node] of Object.entries(NODES_CONFIG)) {
        if (isValidNodeRecord(node)) {
            renderSensorNode(Number(id), node);
        }
    }
}

function syncNodesFromServer(incomingNodes) {
    const cleanIncoming = {};
    for (const [k, v] of Object.entries(incomingNodes || {})) {
        if (isValidNodeRecord(v)) {
            cleanIncoming[String(k)] = {
                name: String(v.name || `SENSOR-${String(k).padStart(2, '0')}`),
                coords: [Number(v.coords[0]), Number(v.coords[1])],
                radius: Number.isFinite(Number(v.radius)) ? Number(v.radius) : DEFAULT_RADIUS
            };
        }
    }

    // Remove deleted nodes without wiping alarms on unchanged nodes
    for (const existingKey of Object.keys(nodeMarkers)) {
        if (!cleanIncoming[existingKey]) {
            if (nodeMarkers[existingKey].resetTimer) {
                clearTimeout(nodeMarkers[existingKey].resetTimer);
            }
            map.removeLayer(nodeMarkers[existingKey].zone);
            map.removeLayer(nodeMarkers[existingKey].dot);
            delete nodeMarkers[existingKey];
        }
    }

    // Add or update only changed nodes
    for (const [key, nextNode] of Object.entries(cleanIncoming)) {
        const prevNode = NODES_CONFIG[key] || NODES_CONFIG[Number(key)];
        const unchanged = (
            prevNode &&
            nodeMarkers[key] &&
            prevNode.name === nextNode.name &&
            Number(prevNode.radius || DEFAULT_RADIUS) === nextNode.radius &&
            Number(prevNode.coords[0]) === nextNode.coords[0] &&
            Number(prevNode.coords[1]) === nextNode.coords[1]
        );
        if (!unchanged) {
            renderSensorNode(Number(key), nextNode);
        }
    }

    NODES_CONFIG = cleanIncoming;
    try {
        localStorage.setItem('cordon_saved_nodes', JSON.stringify(NODES_CONFIG));
    } catch (e) {}

    // Prune triggers for removed nodes, sync moved node coords, and redraw vectors cleanly
    recentTriggers = recentTriggers.filter((t) => Boolean(NODES_CONFIG[String(t.id)]));
    for (const t of recentTriggers) {
        const cfg = NODES_CONFIG[String(t.id)];
        if (cfg) {
            t.coords = cfg.coords.slice();
            t.name = cfg.name;
        }
    }
    redrawVectorsFromTriggers();
    refreshGlobalStatusBadge();
}

function setPlacementMode(active) {
    isPlacementMode = active;
    if (isPlacementMode) {
        const nextId = getRequestedSensorId() ?? getNextSensorId();
        btnAddSensor.classList.add('active');
        btnAddSensor.textContent = `CLICK MAP (#${nextId})`;
        mapContainer.classList.add('placing-cursor');
    } else {
        btnAddSensor.classList.remove('active');
        btnAddSensor.textContent = '+ MAP CLICK [N]';
        mapContainer.classList.remove('placing-cursor');
    }
}

btnAddSensor.addEventListener('click', () => {
    if (!isAuthenticated) return;
    setPlacementMode(!isPlacementMode);
});

btnDeployCoords.addEventListener('click', () => {
    if (!isAuthenticated) return;
    const lat = parseFloat(inputLat.value);
    const lng = parseFloat(inputLng.value);
    if (!Number.isFinite(lat) || !Number.isFinite(lng) || lat < -90 || lat > 90 || lng < -180 || lng > 180) {
        addLogEntry('Invalid coordinates (Lat: -90..90, Lon: -180..180)', '#ff3333');
        return;
    }
    createSensorAt(lat, lng);
    map.panTo([lat, lng], { animate: true, duration: 0.4 });
});

[inputNodeId, inputLat, inputLng, inputRad].filter(Boolean).forEach((inputEl) => {
    inputEl.addEventListener('keydown', (e) => {
        if (e.key === 'Enter') {
            btnDeployCoords.click();
        }
    });
});

document.addEventListener('keydown', (e) => {
    if (!isAuthenticated) return;
    if (e.key === 'Escape' && !wipeOverlay.classList.contains('hidden')) {
        closeWipeModal();
        return;
    }
    if (document.activeElement?.tagName === 'INPUT') return;
    if (e.key === 'n' || e.key === 'N') {
        setPlacementMode(!isPlacementMode);
    } else if (e.key === 'Escape' && isPlacementMode) {
        setPlacementMode(false);
    }
});

function closeWipeModal() {
    wipeOverlay.classList.add('hidden');
    wipeInput.value = '';
    wipeErrorBox.style.display = 'none';
    pendingDeleteNodeId = null;
}

btnClearNodes.addEventListener('click', () => {
    if (!isAuthenticated) return;
    if (Object.keys(NODES_CONFIG).length === 0) {
        addLogEntry('No sensor nodes on map to clear', '#8899a6');
        return;
    }
    openDeleteAuthModal(null);
});

btnWipeCancel.addEventListener('click', () => {
    const wasSingle = pendingDeleteNodeId !== null;
    closeWipeModal();
    addLogEntry(wasSingle ? 'Sensor removal cancelled' : 'Perimeter wipe cancelled', '#8899a6');
});

wipeForm.addEventListener('submit', (e) => {
    e.preventDefault();
    const val = wipeInput.value.trim();
    const isCodeWord = computeAuthHash('cmd', val.toLowerCase()) === '7cc916567ae614a4';
    const isOperatorKey =
        VALID_AUTH_HASHES.includes(computeAuthHash('operator', val)) ||
        VALID_AUTH_HASHES.includes(computeAuthHash('cordon', val));

    if (!isCodeWord && !isOperatorKey) {
        wipeErrorBox.style.display = 'block';
        wipeInput.value = '';
        playTacticalBeep(240, 300, 'sawtooth');
        return;
    }

    const targetId = pendingDeleteNodeId;
    closeWipeModal();

    if (targetId !== null) {
        removeSensorNode(targetId);
        recentTriggers = recentTriggers.filter((t) => String(t.id) !== String(targetId));
        redrawVectorsFromTriggers();
        playTacticalBeep(620, 140, 'sine');
        return;
    }

    clearMapLayersOnly();
    NODES_CONFIG = {};
    saveNodesToStorage();
    refreshGlobalStatusBadge();
    addLogEntry('PERIMETER WIPE EXECUTED: All sensor nodes cleared', '#ffcc00');
    playTacticalBeep(620, 140, 'sine');
    if (isPlacementMode) {
        setPlacementMode(true);
    }
});

map.on('click', (e) => {
    if (!isAuthenticated) return;
    inputLat.value = e.latlng.lat.toFixed(5);
    inputLng.value = e.latlng.lng.toFixed(5);

    if (!isPlacementMode) return;

    createSensorAt(e.latlng.lat, e.latlng.lng);
    setPlacementMode(false);
});

function simulateManualTrigger(flags) {
    if (!isAuthenticated) return;
    const ids = Object.keys(NODES_CONFIG).map(Number).sort((a, b) => a - b);
    if (ids.length === 0) {
        addLogEntry('Deploy at least 1 sensor on map first!', '#ffcc00');
        return;
    }
    if (ids.length === 1) {
        addLogEntry('Note: Deploy 2+ sensors to build movement vector', '#8899a6');
    }
    const chosenId = ids[simCursorIndex % ids.length];
    simCursorIndex = (simCursorIndex + 1) % ids.length;
    handleGatewayPacket({
        id: chosenId,
        type: MSG_ALARM,
        flags: flags,
        radar: (flags & FLAG_RADAR) ? 1 : 0,
        metal: (flags & FLAG_METAL) ? 1 : 0,
        bat: 3.95,
        hops: chosenId > 1 ? 1 : 0,
        rssi: -68.5,
        auth: 'CCM',
        ch: 2
    });
}

document.getElementById('btn-sim-pir').addEventListener('click', () => {
    simulateManualTrigger(FLAG_SEISMIC);
});

document.getElementById('btn-sim-bio').addEventListener('click', () => {
    simulateManualTrigger(FLAG_SEISMIC | FLAG_RADAR);
});

document.getElementById('btn-sim-armed').addEventListener('click', () => {
    simulateManualTrigger(FLAG_SEISMIC | FLAG_RADAR | FLAG_METAL);
});

const btnSimVehicle = document.getElementById('btn-sim-vehicle');
if (btnSimVehicle) {
    btnSimVehicle.addEventListener('click', () => {
        simulateManualTrigger(FLAG_SEISMIC | FLAG_RADAR | FLAG_METAL | FLAG_VEHICLE);
    });
}

let audioCtx = null;

function ensureAudioUnlocked() {
    try {
        if (!audioCtx) {
            audioCtx = new (window.AudioContext || window.webkitAudioContext)();
        }
        if (audioCtx.state === 'suspended') {
            audioCtx.resume().catch(() => {});
        }
    } catch (e) {}
}

document.addEventListener('pointerdown', ensureAudioUnlocked);
document.addEventListener('keydown', ensureAudioUnlocked);

function playTacticalBeep(frequency = 880, durationMs = 180, type = 'sawtooth') {
    try {
        ensureAudioUnlocked();
        // Do not queue suspended alarm beeps into a burst when unlocked later
        if (!audioCtx || audioCtx.state !== 'running') return;

        const osc = audioCtx.createOscillator();
        const gain = audioCtx.createGain();

        osc.type = type;
        osc.frequency.setValueAtTime(frequency, audioCtx.currentTime);

        gain.gain.setValueAtTime(0.32, audioCtx.currentTime);
        gain.gain.exponentialRampToValueAtTime(0.001, audioCtx.currentTime + durationMs / 1000);

        osc.connect(gain);
        gain.connect(audioCtx.destination);

        osc.start();
        osc.stop(audioCtx.currentTime + durationMs / 1000);
    } catch (e) {
        console.warn('Audio unavailable:', e);
    }
}

function triggerAlarmSound(isCritical) {
    if (isCritical) {
        playTacticalBeep(1200, 160, 'sawtooth');
        soundTimers.push(setTimeout(() => {
            if (isAuthenticated) playTacticalBeep(1600, 250, 'sawtooth');
        }, 200));
    } else {
        playTacticalBeep(880, 180, 'square');
        soundTimers.push(setTimeout(() => {
            if (isAuthenticated) playTacticalBeep(1100, 200, 'square');
        }, 210));
    }
}

function addLogEntry(text, color = '#8899a6') {
    const now = new Date();
    const timeStr = now.toTimeString().split(' ')[0];

    eventLog.prepend(createLogElement(timeStr, text, color));
    while (eventLog.children.length > MAX_LOG_ENTRIES) {
        eventLog.removeChild(eventLog.lastElementChild);
    }

    savedLogs.unshift({ time: timeStr, text: String(text ?? ''), color: color });
    saveLogsToStorage();
}

function computeBearingInfo(fromCoords, toCoords) {
    const lat1 = fromCoords[0] * Math.PI / 180;
    const lat2 = toCoords[0] * Math.PI / 180;
    const dLng = (toCoords[1] - fromCoords[1]) * Math.PI / 180;

    const y = Math.sin(dLng) * Math.cos(lat2);
    const x = Math.cos(lat1) * Math.sin(lat2) - Math.sin(lat1) * Math.cos(lat2) * Math.cos(dLng);
    const brng = (Math.atan2(y, x) * 180 / Math.PI + 360) % 360;
    const roundedBrng = Math.round(brng) % 360;

    const dirs = ['N', 'NE', 'E', 'SE', 'S', 'SW', 'W', 'NW'];
    const cardinal = dirs[Math.round(brng / 45) % 8];
    const distMeters = map.distance(fromCoords, toCoords);

    return {
        bearing: roundedBrng,
        cardinal: cardinal,
        distance: distMeters
    };
}

function createArrowHeadMarker(coords, bearingDeg, color) {
    const safeColor = escapeHtml(color);
    const safeDeg = Number(bearingDeg) || 0;
    const svg = `
        <svg width="24" height="24" viewBox="0 0 24 24" style="transform: rotate(${safeDeg}deg); filter: drop-shadow(0 0 5px ${safeColor});">
            <polygon points="12,2 21,21 12,16 3,21" fill="${safeColor}" stroke="#ffffff" stroke-width="1.4"/>
        </svg>
    `;
    const icon = L.divIcon({
        className: 'vector-arrow-icon',
        html: svg,
        iconSize: [24, 24],
        iconAnchor: [12, 12]
    });
    return L.marker(coords, { icon: icon, interactive: false }).addTo(map);
}

function redrawVectorsFromTriggers() {
    clearVectorLayers();

    if (recentTriggers.length < 2) {
        return null;
    }

    const prev = recentTriggers[recentTriggers.length - 2];
    const curr = recentTriggers[recentTriggers.length - 1];
    const threatColor = curr.color || '#ff3333';
    const info = computeBearingInfo(prev.coords, curr.coords);

    // Guard against two nodes placed at identical coordinates
    if (!Number.isFinite(info.distance) || info.distance < 1.0) {
        return null;
    }

    const pathCoords = recentTriggers.map((t) => t.coords);
    const confirmedLine = L.polyline(pathCoords, {
        color: threatColor,
        weight: 3.5,
        opacity: 0.95
    }).addTo(map);
    confirmedLine.bringToFront();
    vectorLayers.push(confirmedLine);

    for (let i = 0; i < recentTriggers.length - 1; i++) {
        const a = recentTriggers[i].coords;
        const b = recentTriggers[i + 1].coords;
        const segInfo = computeBearingInfo(a, b);
        if (segInfo.distance >= 1.0) {
            const mid = [(a[0] + b[0]) / 2, (a[1] + b[1]) / 2];
            const midArrow = createArrowHeadMarker(mid, segInfo.bearing, threatColor);
            vectorLayers.push(midArrow);
        }
    }

    const dLat = curr.coords[0] - prev.coords[0];
    const dLng = curr.coords[1] - prev.coords[1];
    const predictedEnd = [
        curr.coords[0] + dLat * 0.9,
        curr.coords[1] + dLng * 0.9
    ];

    const predictedLine = L.polyline([curr.coords, predictedEnd], {
        color: '#ffcc00',
        weight: 3,
        dashArray: '7, 7',
        opacity: 1.0
    }).addTo(map);
    predictedLine.bringToFront();
    vectorLayers.push(predictedLine);

    const tipArrow = createArrowHeadMarker(predictedEnd, info.bearing, '#ffcc00');
    vectorLayers.push(tipArrow);

    const dtSec = Math.max(0.5, (curr.time - prev.time) / 1000);
    const speedMps = (info.distance / dtSec).toFixed(1);

    const labelIcon = L.divIcon({
        className: 'vector-arrow-icon',
        html: `<div class="vector-hud-label">VEC: ${info.bearing}&deg; ${escapeHtml(info.cardinal)} | ${Math.round(info.distance)}m | ~${escapeHtml(speedMps)} m/s</div>`,
        iconSize: [190, 22],
        iconAnchor: [-14, 11]
    });
    const labelMarker = L.marker(predictedEnd, { icon: labelIcon, interactive: false }).addTo(map);
    vectorLayers.push(labelMarker);

    vectorResetTimer = setTimeout(() => {
        clearVectorLayers();
        recentTriggers = [];
    }, ALARM_DURATION_MS);

    return {
        fromName: prev.name,
        toName: curr.name,
        bearing: info.bearing,
        cardinal: info.cardinal,
        distance: Math.round(info.distance),
        speed: speedMps
    };
}

function updateMovementVector(nodeId, threatColor) {
    const cfgNode = NODES_CONFIG[String(nodeId)] || NODES_CONFIG[nodeId];
    if (!cfgNode) return null;

    const now = Date.now();
    recentTriggers = recentTriggers.filter(
        (item) => (now - item.time) <= ALARM_DURATION_MS && Boolean(NODES_CONFIG[String(item.id)] || NODES_CONFIG[item.id])
    );

    if (recentTriggers.length > 0) {
        const last = recentTriggers[recentTriggers.length - 1];
        // Re-triggering the same node refreshes its timestamp without corrupting the previous segment's velocity
        if (String(last.id) === String(nodeId)) {
            const colorChanged = last.color !== threatColor;
            last.time = now;
            last.color = threatColor;
            if (colorChanged && recentTriggers.length >= 2) {
                redrawVectorsFromTriggers();
            }
            return null;
        }
    }

    recentTriggers.push({
        id: Number(nodeId),
        name: cfgNode.name,
        coords: [Number(cfgNode.coords[0]), Number(cfgNode.coords[1])],
        time: now,
        color: threatColor
    });

    if (recentTriggers.length > 6) {
        recentTriggers.shift();
    }

    return redrawVectorsFromTriggers();
}

function handleGatewayPacket(data) {
    if (!isAuthenticated || !data || typeof data !== 'object') return;

    if (data.cmd === 'load_state' && data.nodes && typeof data.nodes === 'object') {
        syncNodesFromServer(data.nodes);
        return;
    }

    if (data.id === undefined || data.id === null) return;
    const msgType = Number(data.type);
    if (![MSG_HEARTBEAT, MSG_ALARM, MSG_TAMPER].includes(msgType)) return;

    const nodeId = data.id;
    const nodeKey = String(nodeId);
    const nodeInfo = NODES_CONFIG[nodeKey] || NODES_CONFIG[nodeId] || { name: `NODE-${nodeId}`, coords: MAP_CENTER };
    const flags = Number(data.flags || 0);
    const hasBat = data.bat !== null && data.bat !== undefined && data.bat !== '' && Number.isFinite(Number(data.bat));
    const batStr = hasBat ? Number(data.bat).toFixed(2) : '--';
    const hopsNum = Number.isFinite(Number(data.hops)) ? Number(data.hops) : 0;
    const hasRssi = data.rssi !== null && data.rssi !== undefined && data.rssi !== '' && Number.isFinite(Number(data.rssi));
    const rssiStr = hasRssi ? Number(data.rssi).toFixed(1) : null;
    const rssiSuffix = hasRssi ? `, RSSI: ${rssiStr} dBm` : '';
    const authSuffix = data.auth ? `, ${String(data.auth)}` : '';
    const hasCh = data.ch !== null && data.ch !== undefined && data.ch !== '' && Number.isFinite(Number(data.ch));
    const chSuffix = hasCh ? `, CH${Number(data.ch)}` : '';

    const hasRadar   = Boolean(flags & FLAG_RADAR) || Boolean(data.radar);
    const hasMetal   = Boolean(flags & FLAG_METAL) || Boolean(data.metal);
    const hasVehicle = Boolean(flags & FLAG_VEHICLE);
    const hasTamper  = Boolean(flags & FLAG_TAMPER) || (msgType === MSG_TAMPER);

    if (msgType === MSG_HEARTBEAT) {
        updateSensorPopup(nodeKey, {
            batText: batStr,
            rssiText: rssiStr
        });
        addLogEntry(
            `${nodeInfo.name}: OK (BAT: ${batStr}V, Hops: ${hopsNum}${rssiSuffix}${authSuffix}${chSuffix})`,
            '#00ff66'
        );
        return;
    }

    let threatColor = '#ffcc00';
    let threatTitle = 'THERMAL CONTACT (PIR)';
    let isCritical  = false;

    if (hasTamper) {
        threatColor = '#ff00ff';
        threatTitle = 'TAMPER / ENCLOSURE BREACH!';
        isCritical  = true;
    } else if (hasVehicle) {
        threatColor = '#ff1a1a';
        threatTitle = 'VEHICLE DETECTED (PIR+RADAR+HEAVY METAL)';
        isCritical  = true;
    } else if (hasRadar && hasMetal) {
        threatColor = '#ff3333';
        threatTitle = 'ARMED INTRUDER (PIR+RADAR+METAL)';
        isCritical  = true;
    } else if (hasMetal) {
        threatColor = '#ff4444';
        threatTitle = 'FERROMAGNETIC CONTACT (PIR+METAL)';
        isCritical  = true;
    } else if (hasRadar) {
        threatColor = '#ff8800';
        threatTitle = 'BIO-TARGET MOTION (PIR+RADAR)';
        isCritical  = false;
    }

    const vectorInfo = updateMovementVector(nodeId, threatColor);
    const routeInfo = hopsNum > 0 ? `via repeater (${hopsNum} hop)` : 'direct link';
    const rssiHtml = hasRssi ? ` | RSSI: ${escapeHtml(rssiStr)} dBm` : '';
    const vectorHtml = vectorInfo
        ? `<br><span style="color:#ffcc00">VECTOR: ${escapeHtml(vectorInfo.fromName)} &rarr; ${escapeHtml(vectorInfo.toName)} (${vectorInfo.bearing}&deg; ${escapeHtml(vectorInfo.cardinal)}, ~${escapeHtml(vectorInfo.speed)} m/s)</span>`
        : '';

    eventDesc.innerHTML = `
        <b style="color:${escapeHtml(threatColor)}">${escapeHtml(nodeInfo.name)}</b><br>
        ${escapeHtml(threatTitle)}<br>
        <span style="color:#6c7a89">Link: ${escapeHtml(routeInfo)} | BAT: ${escapeHtml(batStr)}V${rssiHtml}</span>${vectorHtml}
    `;

    addLogEntry(`${nodeInfo.name} -> ${threatTitle} [bat:${batStr}V, hops:${hopsNum}${rssiSuffix}${authSuffix}${chSuffix}]`, threatColor);
    if (vectorInfo) {
        addLogEntry(
            `VECTOR TRACKED: ${vectorInfo.fromName} -> ${vectorInfo.toName} | AZM ${vectorInfo.bearing}° ${vectorInfo.cardinal} (${vectorInfo.distance}m, ~${vectorInfo.speed} m/s)`,
            '#ffcc00'
        );
    }
    triggerAlarmSound(isCritical);

    const alarmLevel = isCritical ? 'critical' : 'warning';
    const markerObj = nodeMarkers[nodeKey];
    if (markerObj) {
        markerObj.alarmLevel = alarmLevel;
        markerObj.zone.setStyle({
            color: threatColor,
            fillColor: threatColor,
            fillOpacity: 0.45
        });
        markerObj.dot.setStyle({
            fillColor: threatColor
        });
        updateSensorPopup(nodeKey, {
            statusText: threatTitle,
            statusColor: threatColor,
            batText: batStr,
            rssiText: rssiStr
        });

        map.panTo(nodeInfo.coords, { animate: true, duration: 0.6 });

        if (markerObj.resetTimer) {
            clearTimeout(markerObj.resetTimer);
        }

        markerObj.resetTimer = setTimeout(() => {
            markerObj.alarmLevel = null;
            markerObj.resetTimer = null;
            markerObj.zone.setStyle({
                color: '#00ff66',
                fillColor: '#00ff66',
                fillOpacity: 0.18
            });
            markerObj.dot.setStyle({
                fillColor: '#00ff66'
            });
            updateSensorPopup(nodeKey, {
                statusText: 'STANDBY',
                statusColor: '#00ff66'
            });
            refreshGlobalStatusBadge();
        }, ALARM_DURATION_MS);
    } else {
        unmappedAlarmLevel = (unmappedAlarmLevel === 'critical' || alarmLevel === 'critical') ? 'critical' : 'warning';
        if (unmappedAlarmTimer) {
            clearTimeout(unmappedAlarmTimer);
        }
        unmappedAlarmTimer = setTimeout(() => {
            unmappedAlarmLevel = null;
            unmappedAlarmTimer = null;
            refreshGlobalStatusBadge();
        }, ALARM_DURATION_MS);
    }

    refreshGlobalStatusBadge();
}

function connectWebSocket() {
    if (!isAuthenticated) return;

    if (reconnectTimer) {
        clearTimeout(reconnectTimer);
        reconnectTimer = null;
    }
    if (activeSocket) {
        activeSocket.onclose = null;
        activeSocket.onerror = null;
        activeSocket.onmessage = null;
        try {
            activeSocket.close();
        } catch (e) {}
        activeSocket = null;
    }

    const ws = new WebSocket('ws://localhost:8765');
    activeSocket = ws;

    ws.onopen = () => {
        if (!isAuthenticated) {
            ws.close();
            return;
        }
        isWsOnline = true;
        hasLoggedOffline = false;
        addLogEntry('Gateway link (WebSocket :8765) established', '#00ff66');
        refreshGlobalStatusBadge();
    };

    ws.onmessage = (event) => {
        if (!isAuthenticated) return;
        try {
            const packet = JSON.parse(event.data);
            handleGatewayPacket(packet);
        } catch (err) {
            console.error('JSON parse error:', err, event.data);
        }
    };

    ws.onclose = () => {
        if (!isAuthenticated || activeSocket !== ws) return;
        isWsOnline = false;
        if (!hasLoggedOffline) {
            hasLoggedOffline = true;
            addLogEntry('Gateway link lost. Reconnecting every 3s...', '#ffcc00');
        }
        refreshGlobalStatusBadge();
        reconnectTimer = setTimeout(connectWebSocket, 3000);
    };

    ws.onerror = () => {
        try {
            ws.close();
        } catch (e) {}
    };
}
