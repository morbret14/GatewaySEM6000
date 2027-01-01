"""
Point d'entrée HTTP & Temps Réel (SSE) de la Console Web GatewaySEM6000 (webapp/app.py).
Exécution sans chaîne de build frontale (HTML5/CSS/ES6 servis nativement par FastAPI).
"""

from __future__ import annotations

import asyncio
import base64
import json
import os
import re
import secrets
from contextlib import asynccontextmanager
from pathlib import Path
from typing import Any, AsyncGenerator, Dict, Optional

from fastapi import FastAPI, HTTPException, Query, Request
from fastapi.responses import FileResponse, JSONResponse, Response, StreamingResponse
from fastapi.staticfiles import StaticFiles

from controller import CONSOLE_VERSION, SEMNetworkController

BASE_DIR = Path(__file__).resolve().parent
PROJECT_ROOT = BASE_DIR.parent
STATIC_DIR = BASE_DIR / "static"


def load_local_env(env_path: Path) -> None:
    """Charge un fichier .env simple sans dépendance externe."""
    if not env_path.exists():
        return
    for raw_line in env_path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = line.split("=", 1)
        key = k.strip()
        val = v.strip()
        if len(val) >= 2 and ((val[0] == "'" and val[-1] == "'") or (val[0] == '"' and val[-1] == '"')):
            val = val[1:-1]
        if key and key not in os.environ:
            os.environ[key] = val


def try_load_mqtt_from_wifi_secrets_header(header_path: Path) -> None:
    """Si webapp/.env est absent, récupère automatiquement MQTT_USER/MQTT_PASSWORD depuis include/wifi_secrets.h."""
    if not header_path.exists():
        return
    txt = header_path.read_text(encoding="utf-8", errors="replace")
    for macro, env_key in (("MQTT_USER", "SEM_MQTT_USER"), ("MQTT_PASSWORD", "SEM_MQTT_PASSWORD")):
        if os.environ.get(env_key):
            continue
        m = re.search(rf'#define\s+{macro}\s+"([^"]*)"', txt)
        if m:
            os.environ[env_key] = m.group(1)


load_local_env(BASE_DIR / ".env")
try_load_mqtt_from_wifi_secrets_header(PROJECT_ROOT / "include" / "wifi_secrets.h")

BROKER_HOSTS = os.environ.get("SEM_MQTT_HOSTS", "127.0.0.1,192.168.2.38,192.168.2.58").split(",")
BROKER_PORT = int(os.environ.get("SEM_MQTT_PORT", "1883"))
MQTT_USER = os.environ.get("SEM_MQTT_USER", "sem6000")
MQTT_PASSWORD = os.environ.get("SEM_MQTT_PASSWORD", "")
WEB_USER = os.environ.get("SEM_WEB_USER", "admin").strip() or "admin"
WEB_PASSWORD = os.environ.get("SEM_WEB_PASSWORD", "")
PARK_PIN_HEX = os.environ.get("SEM_PARK_PIN_HEX", "")
HTTP_PORT = int(os.environ.get("SEM_HTTP_PORT", "8090"))
DB_PATH = Path(os.environ.get("SEM_DB_PATH", str(BASE_DIR / "sem_network.db")))
OTA_STAGING_DIR = BASE_DIR / "ota_staging"
PIO_DEFAULT_BIN = PROJECT_ROOT / ".pio" / "build" / "exp-27-tower-domoticz" / "firmware.bin"
KNOWN_MACS_PATH = PROJECT_ROOT / "docs" / "SEM6000 - adresses MAC de mes equipements.txt"

controller = SEMNetworkController(
    broker_hosts=BROKER_HOSTS,
    broker_port=BROKER_PORT,
    mqtt_user=MQTT_USER,
    mqtt_password=MQTT_PASSWORD,
    db_path=DB_PATH,
    known_macs_file=KNOWN_MACS_PATH,
    env_file=BASE_DIR / ".env",
    initial_park_pin_hex=PARK_PIN_HEX,
    ota_staging_dir=OTA_STAGING_DIR,
    pio_default_bin_path=PIO_DEFAULT_BIN,
    http_port=HTTP_PORT,
)


@asynccontextmanager
async def lifespan(app: FastAPI) -> AsyncGenerator[None, None]:
    loop = asyncio.get_running_loop()
    controller.start(loop)
    try:
        yield
    finally:
        controller.stop()


app = FastAPI(
    title="GatewaySEM6000 — Console de Supervision & Gouvernance",
    version=CONSOLE_VERSION,
    lifespan=lifespan,
)


@app.middleware("http")
async def http_basic_auth_middleware(request: Request, call_next: Any) -> Response:
    # L'endpoint OTA ESP32 utilise son propre jeton éphémère (?token=...)
    if not WEB_PASSWORD or request.url.path == "/api/ota/firmware.bin":
        return await call_next(request)

    auth = request.headers.get("authorization", "")
    if auth.startswith("Basic "):
        try:
            decoded = base64.b64decode(auth[6:].strip()).decode("utf-8", errors="strict")
            user, pwd = decoded.split(":", 1)
            if secrets.compare_digest(user, WEB_USER) and secrets.compare_digest(pwd, WEB_PASSWORD):
                return await call_next(request)
        except Exception:
            pass

    return Response(
        content="Authentification requise.",
        status_code=401,
        headers={"WWW-Authenticate": 'Basic realm="GatewaySEM6000"'},
    )

app.mount("/static", StaticFiles(directory=str(STATIC_DIR)), name="static")


@app.get("/", include_in_schema=False)
async def root_index() -> FileResponse:
    return FileResponse(str(STATIC_DIR / "index.html"))


@app.get("/api/state")
async def get_full_state() -> JSONResponse:
    return JSONResponse(controller.build_network_snapshot())


@app.get("/api/events")
async def sse_events(request: Request) -> StreamingResponse:
    queue = controller.subscribe_sse()

    async def event_stream() -> AsyncGenerator[str, None]:
        try:
            init_payload = json.dumps(controller.build_network_snapshot(), ensure_ascii=False)
            yield f"event: snapshot\ndata: {init_payload}\n\n"

            while True:
                if await request.is_disconnected():
                    break
                try:
                    _trigger = await asyncio.wait_for(queue.get(), timeout=15.0)
                    # Regroupe les rafales MQTT (ex. 5 topics publiés en 20 ms) en un seul snapshot propre
                    await asyncio.sleep(0.12)
                    while not queue.empty():
                        queue.get_nowait()
                    snap_json = json.dumps(controller.build_network_snapshot(), ensure_ascii=False)
                    yield f"event: snapshot\ndata: {snap_json}\n\n"
                except asyncio.TimeoutError:
                    yield ": keepalive\n\n"
        finally:
            controller.unsubscribe_sse(queue)

    return StreamingResponse(
        event_stream(),
        media_type="text/event-stream",
        headers={"Cache-Control": "no-cache", "X-Accel-Buffering": "no"},
    )


@app.get("/api/audit")
async def get_audit_log(
    limit: int = Query(default=100, ge=1, le=500),
    pillar: Optional[str] = Query(default=None),
) -> JSONResponse:
    return JSONResponse({"events": controller.store.list_audit_events(limit=limit, pillar=pillar)})


@app.get("/api/plugs/{plug_uid}/rssi-history")
async def get_plug_rssi_history(plug_uid: str, hours: int = Query(default=24, ge=1, le=336)) -> JSONResponse:
    snap = controller.build_network_snapshot()
    plug = next((p for p in snap["plugs"] if p["plug_uid"] == plug_uid), None)
    if not plug:
        raise HTTPException(status_code=404, detail="Prise introuvable.")
    series = controller.store.get_rssi_series(plug["mac"], hours=hours)
    return JSONResponse({"plug_uid": plug_uid, "mac": plug["mac"], "series_by_tower": series})


@app.post("/api/towers/{tower_uid}/config")
async def api_update_tower_config(tower_uid: str, body: Dict[str, Any]) -> JSONResponse:
    try:
        applied = controller.update_tower_config(tower_uid, body)
        return JSONResponse({"ok": True, "applied": applied})
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc)) from exc


@app.post("/api/towers/{tower_uid}/mode")
async def api_send_tower_mode(tower_uid: str, body: Dict[str, Any]) -> JSONResponse:
    try:
        mode = str(body.get("mode", "")).strip()
        controller.send_tower_mode(tower_uid, mode)
        return JSONResponse({"ok": True, "mode": mode})
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc)) from exc


@app.post("/api/towers/{tower_uid}/sleep")
async def api_request_tower_sleep(tower_uid: str, body: Optional[Dict[str, Any]] = None) -> JSONResponse:
    try:
        drain = bool((body or {}).get("drain_confirmed", False))
        res = controller.request_tower_sleep(tower_uid, drain_confirmed=drain)
        return JSONResponse({"ok": True, **res})
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc)) from exc


@app.post("/api/towers/{tower_uid}/wifi")
async def api_update_tower_wifi(tower_uid: str, body: Dict[str, Any]) -> JSONResponse:
    try:
        res = controller.update_tower_wifi(tower_uid, body)
        return JSONResponse({"ok": True, "updated": res})
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc)) from exc


@app.post("/api/plugs/seed-known-names")
async def api_seed_known_names() -> JSONResponse:
    try:
        count = controller.seed_known_equipment_names()
        return JSONResponse({"ok": True, "updated_count": count})
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc)) from exc


@app.post("/api/plugs/{plug_uid}/fiche")
async def api_update_plug_fiche(plug_uid: str, body: Dict[str, Any]) -> JSONResponse:
    res = controller.update_plug_registry_and_hw(
        plug_uid,
        registry_patch=body.get("registry"),
        hw_patch=body.get("hardware_config"),
    )
    return JSONResponse({"ok": True, **res})


@app.post("/api/plugs/{plug_uid}/assign")
async def api_assign_plug(plug_uid: str, body: Dict[str, Any]) -> JSONResponse:
    dec = controller.assign_plug(
        plug_uid=plug_uid,
        assigned_tower_uid=str(body.get("assigned_tower_uid", "")).strip(),
        pinned=bool(body.get("pinned", False)),
        reason_fr=str(body.get("reason_fr", "")).strip(),
        target_admin_state=body.get("admin_state"),
    )
    return JSONResponse({"ok": True, "decision": dec})


@app.post("/api/plugs/{plug_uid}/relay")
async def api_plug_relay(plug_uid: str, body: Dict[str, Any]) -> JSONResponse:
    try:
        res = controller.send_plug_relay(plug_uid, bool(body.get("on", True)))
        return JSONResponse({"ok": True, **res})
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc)) from exc


@app.post("/api/plugs/{plug_uid}/set-index")
async def api_plug_set_index(plug_uid: str, body: Dict[str, Any]) -> JSONResponse:
    try:
        if "index_wh" in body and body["index_wh"] is not None:
            new_wh = int(round(float(body["index_wh"])))
        elif "index_kwh" in body and body["index_kwh"] is not None:
            new_wh = int(round(float(body["index_kwh"]) * 1000.0))
        else:
            raise ValueError("Paramètre index_kwh ou index_wh requis.")
        reason = str(body.get("reason_fr", "")).strip()
        res = controller.set_plug_index_wh(plug_uid, new_wh, reason_fr=reason)
        return JSONResponse({"ok": True, **res})
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc)) from exc


@app.post("/api/plugs/{plug_uid}/rollback")
async def api_rollback_plug(plug_uid: str) -> JSONResponse:
    try:
        dec = controller.rollback_plug_decision(plug_uid)
        return JSONResponse({"ok": True, "decision": dec})
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc)) from exc


@app.post("/api/recommendations/{rec_id}/approve")
async def api_approve_rec(rec_id: str, body: Optional[Dict[str, Any]] = None) -> JSONResponse:
    try:
        pin = bool((body or {}).get("pin_after", False))
        dec = controller.approve_recommendation(rec_id, pin_after=pin)
        return JSONResponse({"ok": True, "decision": dec})
    except ValueError as exc:
        raise HTTPException(status_code=404, detail=str(exc)) from exc


@app.post("/api/recommendations/{rec_id}/dismiss")
async def api_dismiss_rec(rec_id: str, body: Optional[Dict[str, Any]] = None) -> JSONResponse:
    pin_cur = bool((body or {}).get("pin_current", False))
    controller.dismiss_recommendation(rec_id, pin_current=pin_cur)
    return JSONResponse({"ok": True})


@app.post("/api/policies/global")
async def api_update_policy(body: Dict[str, Any]) -> JSONResponse:
    merged = controller.update_global_policy(body)
    return JSONResponse({"ok": True, "policy": merged})


@app.post("/api/policies/observability")
async def api_update_observability_policy(body: Dict[str, Any]) -> JSONResponse:
    merged = controller.update_observability_policy(body)
    return JSONResponse({"ok": True, "observability_policy": merged})


@app.post("/api/policies/network")
async def api_update_network_policy(body: Dict[str, Any]) -> JSONResponse:
    try:
        merged = controller.update_network_policy(body)
        return JSONResponse({"ok": True, "network_policy": merged})
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc)) from exc


@app.post("/api/diagnostics/check-now")
async def api_diagnostics_check_now() -> JSONResponse:
    diag = controller.run_diagnostics_check(record_snapshot=True, force_tower_refresh=True)
    return JSONResponse({"ok": True, "diagnostics": diag})


@app.post("/api/diagnostics/reset-l2")
async def api_diagnostics_reset_l2(body: Optional[Dict[str, Any]] = None) -> JSONResponse:
    try:
        target = str((body or {}).get("tower_uid", "all") or "all").strip()
        res = controller.reset_learning_counters(target_tower_uid=target)
        return JSONResponse({"ok": True, **res})
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc)) from exc


@app.post("/api/diagnostics/clear-crashes")
async def api_diagnostics_clear_crashes(body: Optional[Dict[str, Any]] = None) -> JSONResponse:
    try:
        target = str((body or {}).get("tower_uid", "all") or "all").strip()
        res = controller.clear_crash_counters(target_tower_uid=target)
        return JSONResponse({"ok": True, **res})
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc)) from exc


@app.get("/api/diagnostics/bundle")
async def api_diagnostics_bundle() -> JSONResponse:
    return JSONResponse(controller.build_diagnostics_bundle())


@app.get("/api/backups")
async def api_list_backups() -> JSONResponse:
    return JSONResponse(controller.list_vault_archives())


@app.post("/api/backups/snapshot")
async def api_create_backup_snapshot(body: Optional[Dict[str, Any]] = None) -> JSONResponse:
    try:
        note = str((body or {}).get("note_fr", "") or "").strip()
        res = controller.create_manual_vault_backup(note_fr=note)
        return JSONResponse({"ok": True, **res})
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc)) from exc


@app.get("/api/backups/download")
async def api_download_backup(archive_id: str = Query(default="latest.json")) -> Response:
    try:
        bundle = controller.get_vault_archive_bundle(archive_id=archive_id)
        safe_name = Path(archive_id).name
        if safe_name == "latest.json":
            ts = str(bundle.get("created_at") or "").replace(":", "-").replace("+", "_")[:19]
            safe_name = f"sem6000_fleet_backup_{ts or 'latest'}.json"
        raw_txt = json.dumps(bundle, ensure_ascii=False, indent=2) + "\n"
        return Response(
            content=raw_txt,
            media_type="application/json; charset=utf-8",
            headers={"Content-Disposition": f'attachment; filename="{safe_name}"'},
        )
    except ValueError as exc:
        raise HTTPException(status_code=404, detail=str(exc)) from exc


@app.post("/api/backups/preview")
async def api_preview_backup_restore(body: Dict[str, Any]) -> JSONResponse:
    try:
        arc_id = str(body.get("archive_id", "") or "").strip()
        up_bundle = body.get("bundle") if isinstance(body.get("bundle"), dict) else None
        preview = controller.preview_vault_restore(archive_id=arc_id, uploaded_bundle=up_bundle)
        return JSONResponse({"ok": True, "preview": preview})
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc)) from exc


@app.post("/api/backups/restore")
async def api_execute_backup_restore(body: Dict[str, Any]) -> JSONResponse:
    try:
        mode = str(body.get("mode", "CONFIG_ONLY") or "CONFIG_ONLY").strip()
        arc_id = str(body.get("archive_id", "") or "").strip()
        up_bundle = body.get("bundle") if isinstance(body.get("bundle"), dict) else None
        force_ack = bool(body.get("force_ack", False))
        res = controller.execute_vault_restore(
            mode=mode,
            archive_id=arc_id,
            uploaded_bundle=up_bundle,
            force_ack=force_ack,
        )
        return JSONResponse({"ok": True, **res})
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc)) from exc


@app.post("/api/backups/dismiss-virgin-alert")
async def api_dismiss_virgin_alert() -> JSONResponse:
    res = controller.dismiss_broker_virgin_alert()
    return JSONResponse({"ok": True, **res})


@app.post("/api/security/park-pin")
async def api_set_park_pin(body: Dict[str, Any]) -> JSONResponse:
    try:
        res = controller.set_park_pin_hex(str(body.get("new_pin_hex", "")).strip())
        return JSONResponse({"ok": True, **res})
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc)) from exc


@app.post("/api/ota/stage-local-build")
async def api_ota_stage_local_build() -> JSONResponse:
    try:
        meta = controller.stage_ota_from_local_pio_build()
        return JSONResponse({"ok": True, "staged": meta})
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc)) from exc


@app.post("/api/ota/upload")
async def api_ota_upload(request: Request) -> JSONResponse:
    try:
        raw = await request.body()
        fname = request.headers.get("x-filename", "firmware.bin")
        meta = controller.stage_ota_firmware_bytes(raw, source_name=fname)
        return JSONResponse({"ok": True, "staged": meta})
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc)) from exc


@app.post("/api/towers/{tower_uid}/ota")
async def api_trigger_tower_ota(tower_uid: str, body: Optional[Dict[str, Any]] = None) -> JSONResponse:
    try:
        host_ov = str((body or {}).get("server_host", "")).strip()
        res = controller.trigger_tower_ota(tower_uid, host_override=host_ov)
        return JSONResponse({"ok": True, **res})
    except ValueError as exc:
        raise HTTPException(status_code=400, detail=str(exc)) from exc


@app.get("/api/ota/firmware.bin", include_in_schema=False)
async def api_serve_ota_firmware(token: str = Query(...)) -> FileResponse:
    bin_path = controller.validate_ota_token(token)
    if not bin_path:
        raise HTTPException(status_code=403, detail="Jeton OTA invalide ou expiré.")
    return FileResponse(str(bin_path), media_type="application/octet-stream", filename="firmware.bin")
