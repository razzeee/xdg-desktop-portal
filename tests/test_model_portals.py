# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
#
# This file is formatted with Python Black

import base64
import fcntl
import json
import os
import select
import socket
import threading
import xml.etree.ElementTree as ET
import zlib
from contextlib import contextmanager
from itertools import count
from pathlib import Path

import dbus
import pytest
from gi.repository import GLib

import tests.xdp_utils as xdp
from tests.model_daemon import ModelDaemon

BUS_NAME = "org.freedesktop.portal.Desktop"
DESKTOP_PATH = "/org/freedesktop/portal/desktop"
INVALID_ARGUMENT = "org.freedesktop.portal.Error.InvalidArgument"
ACCESS_DENIED = "org.freedesktop.DBus.Error.AccessDenied"
REQUIRED_SEALS = fcntl.F_SEAL_GROW | fcntl.F_SEAL_WRITE | fcntl.F_SEAL_SHRINK

LANGUAGE = "experimental.Language1"
SPOKEN_LANGUAGE = "experimental.SpokenLanguage1"
VISION = "experimental.Vision1"

MODALITIES = (
    pytest.param(LANGUAGE, "language.summarize", id="language"),
    pytest.param(SPOKEN_LANGUAGE, "speech.transcribe", id="spoken-language"),
    pytest.param(VISION, "vision.describe", id="vision"),
)

VISION_STREAMS = (
    pytest.param(
        "StreamDescribe",
        "vision.describe",
        "VisionTextReceived",
        [("A cat.", False), ("", True)],
        id="describe",
    ),
    pytest.param(
        "StreamOcr",
        "vision.ocr",
        "VisionTextReceived",
        [("CAT", False), ("", True)],
        id="ocr",
    ),
    pytest.param(
        "StreamDetect",
        "vision.detect",
        "VisionDetectionsReceived",
        [([("cat", 0.9, 0.1, 0.2, 0.3, 0.4)], True)],
        id="detect",
    ),
    pytest.param(
        "StreamSegment",
        "vision.segment",
        "VisionMasksReceived",
        [([("cat", 0.8, 0.1, 0.2, 0.3, 0.4, "AA==", 2, 2)], True)],
        id="segment",
    ),
    pytest.param(
        "StreamDepth",
        "vision.depth",
        "VisionDepthReceived",
        [((2, 1, [1.0, 2.0], "meter", 1.0, 2.0), True)],
        id="depth",
    ),
)

_session_tokens = count()
SCREENSHOT_PNG = base64.b64decode(
    "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR4nGNgYGAAAAAEAAH2FzhVAAAAAElFTkSuQmCC"
)


@pytest.fixture
def xdp_overwrite_env():
    return {
        "XDG_DESKTOP_PORTAL_ENABLE_EXPERIMENTAL": "Language1,SpokenLanguage1,Vision1"
    }


@pytest.fixture
def daemon(create_test_dirs):
    path = os.path.join(os.environ["XDG_RUNTIME_DIR"], "aileron.socket")
    with ModelDaemon(path) as server:
        thread = threading.Thread(
            target=server.serve_forever, kwargs={"poll_interval": 0.02}
        )
        thread.start()
        try:
            yield server
        finally:
            server.release.set()
            server.shutdown()
            thread.join()


def _plain(value):
    if isinstance(value, dbus.ByteArray):
        return bytes(value)
    if isinstance(value, dict):
        return {_plain(key): _plain(item) for key, item in value.items()}
    if isinstance(value, tuple):
        return tuple(_plain(item) for item in value)
    if isinstance(value, list):
        if str(getattr(value, "signature", "")) == "y":
            return bytes(value)
        return [_plain(item) for item in value]
    if isinstance(value, dbus.Boolean):
        return bool(value)
    if isinstance(value, int):
        return int(value)
    if isinstance(value, float):
        return float(value)
    if isinstance(value, str):
        return str(value)
    return value


def _sender_token(bus):
    return bus.get_unique_name().lstrip(":").replace(".", "_")


def _new_bus():
    return dbus.bus.BusConnection(os.environ["DBUS_SESSION_BUS_ADDRESS"])


def _create_session(
    bus,
    portal,
    use_case,
    *,
    parent_window="",
    instructions="Session instructions",
):
    interface = xdp.get_portal_iface(bus, portal)
    token = f"model_session_{next(_session_tokens)}"
    request = xdp.Request(bus, interface)
    response = request.call(
        "CreateSession",
        parent_window=parent_window,
        use_case=use_case,
        instructions=instructions,
        options={
            "session_handle_token": dbus.String(token, variant_level=1),
        },
    )

    assert response is not None
    assert response.response == 0
    session = xdp.Session.from_response(bus, response)
    return interface, session, request, token


def _close_session(session):
    session.close(wait_for_impl=False)


@contextmanager
def _record_signals(bus, portal, names):
    received: dict[str, list[tuple[object, ...]]] = {name: [] for name in names}
    matches = []

    for name in names:

        def on_signal(*args, _name=name):
            received[_name].append(args)

        matches.append(
            bus.add_signal_receiver(
                on_signal,
                signal_name=name,
                dbus_interface=f"org.freedesktop.portal.{portal}",
                path=DESKTOP_PATH,
                bus_name=BUS_NAME,
            )
        )

    try:
        yield received
    finally:
        for match in matches:
            match.remove()


def _payloads(events, request, session):
    assert events
    assert all(
        (str(event[0]), str(event[1])) == (request.handle, str(session.handle))
        for event in events
    )
    return [tuple(_plain(item) for item in event[2:]) for event in events]


def _assert_loading(events, request, session):
    assert _payloads(events, request, session) == [("preparing model",)]


@contextmanager
def _close_when(closable, ready, *, wait_for_impl=False):
    closed = False

    def close_when_ready():
        nonlocal closed
        if not ready():
            return GLib.SOURCE_CONTINUE

        closed = True
        closable.close(wait_for_impl=wait_for_impl)
        return GLib.SOURCE_REMOVE

    source_id = GLib.timeout_add(1, close_when_ready)
    try:
        yield
    finally:
        if not closed:
            GLib.source_remove(source_id)


def _new_memfd(name, contents):
    fd = os.memfd_create(name, os.MFD_ALLOW_SEALING)
    os.write(fd, contents)
    os.lseek(fd, 0, os.SEEK_SET)
    return fd


def _assert_media(daemon, contents):
    assert len(daemon.media) == 1
    data, seals = daemon.media[0]
    assert data == contents
    assert seals & REQUIRED_SEALS == REQUIRED_SEALS


@contextmanager
def _expect_dbus_error(name):
    with pytest.raises(dbus.exceptions.DBusException) as excinfo:
        yield excinfo
    assert excinfo.value.get_dbus_name() == name


def _call_as_session_owner(portal, request, method, **kwargs):
    other = _new_bus()
    try:
        foreign = xdp.get_portal_iface(other, portal)
        with _expect_dbus_error(ACCESS_DENIED):
            getattr(foreign, method)(*kwargs.values())
    finally:
        other.close()
    return request.call(method, **kwargs)


def _vision_options(method):
    options = {
        "execution_mode": dbus.String("background", variant_level=1),
    }
    if method == "StreamSegment":
        points = [(0.1, 0.2, True), (0.7, 0.8, False)]
        boxes = [(0.1, 0.2, 0.3, 0.4)]
        options["point_prompts"] = dbus.Array(
            [dbus.Struct(point, signature="ddb") for point in points],
            signature="(ddb)",
            variant_level=1,
        )
        options["box_prompts"] = dbus.Array(
            [dbus.Struct(box, signature="dddd") for box in boxes],
            signature="(dddd)",
            variant_level=1,
        )
        return options, ("background", points, boxes)
    return options, ("background",)


class TestModelPortals:
    @pytest.mark.parametrize(
        "xdp_overwrite_env,enabled",
        [
            ({}, set()),
            (
                {"XDG_DESKTOP_PORTAL_ENABLE_EXPERIMENTAL": "SpokenLanguage1"},
                {SPOKEN_LANGUAGE},
            ),
        ],
    )
    def test_experimental_opt_in(self, portals, dbus_con, enabled):
        desktop = xdp.get_xdp_dbus_object(dbus_con)
        xml = desktop.Introspect(dbus_interface="org.freedesktop.DBus.Introspectable")
        interfaces = {
            node.attrib["name"] for node in ET.fromstring(xml).findall("interface")
        }
        for portal in (LANGUAGE, SPOKEN_LANGUAGE, VISION):
            assert (f"org.freedesktop.portal.{portal}" in interfaces) == (
                portal in enabled
            )

    @pytest.mark.parametrize("portal,use_case", MODALITIES)
    @pytest.mark.parametrize(
        "xdp_app_info",
        [xdp.AppInfoFlatpak(entitlements_version=1)],
        indirect=True,
    )
    def test_model_portal_requires_entitlement(
        self, daemon, portals, dbus_con, portal, use_case
    ):
        interface = xdp.get_portal_iface(dbus_con, portal)
        with _expect_dbus_error("org.freedesktop.portal.Error.NotAllowed"):
            interface.GetUseCaseAvailability(use_case, {})
        assert not daemon.calls["GetUseCaseAvailability"]

    @pytest.mark.parametrize(
        "xdp_app_info,portal,use_case",
        [
            (
                xdp.AppInfoFlatpak(
                    entitlements_version=1,
                    entitlements=[f"org.freedesktop.portal.{portal}"],
                ),
                portal,
                use_case,
            )
            for portal, use_case in [
                (LANGUAGE, "language.summarize"),
                (SPOKEN_LANGUAGE, "speech.transcribe"),
                (VISION, "vision.describe"),
            ]
        ],
        indirect=["xdp_app_info"],
    )
    def test_model_portal_with_entitlement(
        self, daemon, portals, dbus_con, portal, use_case
    ):
        interface = xdp.get_portal_iface(dbus_con, portal)
        available, _, _ = interface.GetUseCaseAvailability(use_case, {})
        assert available
        assert daemon.calls["GetUseCaseAvailability"]

    @pytest.mark.parametrize(
        "xdp_app_info",
        [
            xdp.AppInfoFlatpak(
                entitlements_version=1,
                entitlements=[f"org.freedesktop.portal.{LANGUAGE}"],
            )
        ],
        indirect=True,
    )
    @pytest.mark.parametrize("method", ["MeasureRequest", "StreamAnnotate"])
    def test_language_image_requires_vision_entitlement(
        self, daemon, portals, dbus_con, method
    ):
        interface, session, _, _ = _create_session(
            dbus_con, LANGUAGE, "language.analyze"
        )
        fd = _new_memfd("not-authorized", b"image")
        try:
            result = xdp.Request(dbus_con, interface).call(
                method,
                session_handle=session.handle,
                input_json='[{"type":"input_image","fd_index":0,"mime_type":"image/png"}]',
                media_fds=dbus.Array([dbus.types.UnixFd(fd)], signature="h"),
                **(
                    dict(
                        guided=False,
                        fields=dbus.Array([], signature="(sssb)"),
                        tools=dbus.Array([], signature="(sss)"),
                    )
                    if method == "MeasureRequest"
                    else {}
                ),
                options={},
            )
        finally:
            os.close(fd)
        assert result is not None
        assert result.response == 2
        assert result.results["error_name"] == "org.freedesktop.portal.Error.NotAllowed"
        assert not daemon.calls["EnableImageInput"]
        assert not daemon.calls["MeasureRequest"]
        assert not daemon.calls["StreamResponse"]
        assert not daemon.media

    @pytest.mark.parametrize(
        "xdp_app_info",
        [
            xdp.AppInfoFlatpak(
                entitlements_version=1,
                entitlements=[f"org.freedesktop.portal.{LANGUAGE}"],
            )
        ],
        indirect=True,
    )
    def test_audio_prompt_with_language_entitlement(self, daemon, portals, dbus_con):
        interface, session, _, _ = _create_session(
            dbus_con, LANGUAGE, "language.analyze"
        )
        fd = _new_memfd("audio", b"fixture")
        try:
            response = xdp.Request(dbus_con, interface).call(
                "StreamResponse",
                session_handle=session.handle,
                input_json='[{"type":"input_audio","fd_index":0,"mime_type":"audio/wav"}]',
                media_fds=dbus.Array([dbus.types.UnixFd(fd)], signature="h"),
                options={},
            )
            assert response is not None
            assert response.response == 0
            assert len(daemon.calls["EnableAudioInput"]) == 1
            daemon.failure = {
                "error": "aileron.Inference.UnsupportedInput",
                "parameters": {"reason": "audio unavailable"},
            }
            response = xdp.Request(dbus_con, interface).call(
                "StreamResponse",
                session_handle=session.handle,
                input_json='[{"type":"input_audio","fd_index":0,"mime_type":"audio/wav"}]',
                media_fds=dbus.Array([dbus.types.UnixFd(fd)], signature="h"),
                options={},
            )
            assert response is not None
            assert (
                response.results["error_name"]
                == "org.freedesktop.portal.Error.UnsupportedInput"
            )
        finally:
            daemon.failure = None
            os.close(fd)
            _close_session(session)

    def test_cancel_before_daemon_opens_media(self, daemon, portals, dbus_con):
        speech, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.transcribe"
        )
        language, other, _, _ = _create_session(dbus_con, LANGUAGE, "language.embed")
        daemon.stall = "StreamTranscribe"
        contents = b"first request's immutable media"
        fd = _new_memfd("slow-reader", contents)
        request = xdp.Request(dbus_con, speech)
        try:
            with _close_when(request, lambda: bool(daemon.calls["StreamTranscribe"])):
                response = request.call(
                    "StreamTranscribe",
                    session_handle=session.handle,
                    audio_fd=dbus.types.UnixFd(fd),
                    options={},
                )
            assert response is None
        finally:
            os.close(fd)
        xdp.wait_for(
            lambda: (
                daemon.calls["CancelRequest"]
                == [{"session_id": "private-id", "request_number": 1}]
            )
        )
        response = xdp.Request(dbus_con, language).call(
            "StreamEmbed",
            session_handle=other.handle,
            text="another session",
            options={},
        )
        assert response is not None
        assert response.response == 0
        daemon.release.set()
        xdp.wait_for(lambda: bool(daemon.media))
        _assert_media(daemon, contents)

    def test_cancel_at_media_capacity(self, daemon, portals, dbus_con):
        speech = xdp.get_portal_iface(dbus_con, SPOKEN_LANGUAGE)
        sessions = [
            _create_session(dbus_con, SPOKEN_LANGUAGE, "speech.transcribe")[1]
            for _ in range(16)
        ]
        language, other, _, _ = _create_session(dbus_con, LANGUAGE, "language.embed")
        daemon.stall = "StreamTranscribe"
        fd = _new_memfd("saturated", b"audio")
        try:
            handles = [
                speech.StreamTranscribe(session.handle, dbus.types.UnixFd(fd), {})
                for session in sessions
            ]
            xdp.wait_for(lambda: len(daemon.calls["StreamTranscribe"]) == 16)
            dbus_con.get_object(BUS_NAME, handles[0]).Close(
                dbus_interface="org.freedesktop.portal.Request"
            )
            xdp.wait_for(lambda: bool(daemon.calls["CancelRequest"]))
            response = xdp.Request(dbus_con, language).call(
                "StreamEmbed", session_handle=other.handle, text="available", options={}
            )
            assert response is not None
            assert response.response == 0
        finally:
            daemon.release.set()
            os.close(fd)
        xdp.wait_for(lambda: len(daemon.media) == 16)

    def test_queued_media_bound(self, daemon, portals, dbus_con):
        speech, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.transcribe"
        )
        daemon.stall = "StreamTranscribe"
        fd = _new_memfd("queued", bytes(4))
        try:
            for _ in range(16):
                speech.StreamTranscribe(session.handle, dbus.types.UnixFd(fd), {})
            response = xdp.Request(dbus_con, speech).call(
                "StreamTranscribe",
                session_handle=session.handle,
                audio_fd=dbus.types.UnixFd(fd),
                options={},
            )
            assert response is not None
            assert response.response == 2
            assert response.results["error_name"] == "org.freedesktop.DBus.Error.Failed"
            assert len(daemon.calls["StreamTranscribe"]) == 1
            batch = xdp.Request(dbus_con, speech).call(
                "StreamTranscribeClips",
                session_handle=session.handle,
                audio_fds=dbus.Array([dbus.types.UnixFd(fd)], signature="h"),
                options={},
            )
            assert batch is not None
            assert batch.results["error_name"] == "org.freedesktop.portal.Error.Failed"
            assert batch.results["error"] == "Transcription failed"
            daemon.release.set()
            xdp.wait_for(lambda: len(daemon.media) == 16)
        finally:
            os.close(fd)

    def test_close_prewarm_does_not_cancel_session_inference(
        self, daemon, portals, dbus_con
    ):
        language, session, _, _ = _create_session(dbus_con, LANGUAGE, "language.embed")
        daemon.stall = "Prewarm"
        request = xdp.Request(dbus_con, language)
        with _close_when(request, lambda: bool(daemon.calls["Prewarm"])):
            assert (
                request.call("Prewarm", session_handle=session.handle, options={})
                is None
            )
        second = xdp.Request(dbus_con, language)
        language.StreamEmbed(
            session.handle, "still active", {"handle_token": second.handle_token}
        )
        assert not daemon.calls["StreamEmbed"]
        daemon.release.set()
        xdp.wait_for(lambda: second.response is not None)
        assert second.response is not None
        assert second.response.response == 0
        assert not daemon.calls["CancelRequest"]

    @pytest.mark.parametrize("second", ["StreamEmbed", "Prewarm"])
    @pytest.mark.parametrize("cancel_fails", [True, False])
    def test_cancel_with_another_request_on_session(
        self, daemon, portals, dbus_con, second, cancel_fails
    ):
        language, session, _, _ = _create_session(dbus_con, LANGUAGE, "language.embed")
        daemon.stall = "StreamEmbed"
        first = language.StreamEmbed(session.handle, "first", {})
        xdp.wait_for(lambda: len(daemon.calls["StreamEmbed"]) == 1)
        request = xdp.Request(dbus_con, language)
        first_request = dbus.Interface(
            dbus_con.get_object(BUS_NAME, first), "org.freedesktop.portal.Request"
        )

        args = ("second",) if second == "StreamEmbed" else ()
        handle = getattr(language, second)(
            session.handle, *args, {"handle_token": request.handle_token}
        )
        assert handle == request.handle
        assert len(daemon.calls["StreamEmbed"]) == 1
        assert not daemon.calls["Prewarm"]
        daemon.stall = None
        if cancel_fails:
            daemon.failure = {"error": "org.varlink.service.MethodNotImplemented"}
        first_request.Close()
        xdp.wait_for(lambda: request.response is not None)
        assert request.response is not None
        if cancel_fails:
            assert request.response.response == 2
            assert (
                request.response.results["error_name"]
                == "org.freedesktop.DBus.Error.Failed"
            )
            assert daemon.failure["error"] in request.response.results["error"]
            assert len(daemon.calls["StreamEmbed"]) == 1
            assert not daemon.calls["Prewarm"]
        else:
            assert request.response.response == 0
        assert daemon.calls["CancelRequest"] == [
            {"session_id": "private-id", "request_number": 1}
        ]
        if cancel_fails:
            daemon.failure = None
            response = xdp.Request(dbus_con, language).call(
                "Prewarm", session_handle=session.handle, options={}
            )
            assert response is not None
            assert response.response == 0
            assert len(daemon.calls["CancelRequest"]) == 2

    @pytest.mark.parametrize("vector", ["invalid", ["NaN"]])
    def test_malformed_intermediate_embedding(self, daemon, portals, dbus_con, vector):
        language, session, _, _ = _create_session(dbus_con, LANGUAGE, "language.embed")
        replies = daemon.replies

        def invalid_embedding(method, params):
            if method == "StreamEmbed":
                yield {"embedding": vector, "embedding_pipeline_id": "pipeline"}
            yield from replies(method, params)

        daemon.replies = invalid_embedding
        response = xdp.Request(dbus_con, language).call(
            "StreamEmbed", session_handle=session.handle, text="test", options={}
        )
        assert response is not None
        assert response.response == 2

    def test_prewarm_overload(self, daemon, portals, dbus_con):
        sessions = [
            _create_session(dbus_con, LANGUAGE, "language.embed")[1] for _ in range(4)
        ]
        language = xdp.get_portal_iface(dbus_con, LANGUAGE)
        daemon.stall = "Prewarm"
        for session in sessions:
            language.Prewarm(session.handle, {})
        xdp.wait_for(lambda: len(daemon.calls["Prewarm"]) == 4)
        response = xdp.Request(dbus_con, language).call(
            "Prewarm", session_handle=session.handle, options={}
        )
        assert response is not None
        assert response.response == 2
        assert response.results["error_name"] == "org.freedesktop.DBus.Error.Failed"
        assert "aileron.Inference.ModelUnavailable" in response.results["error"]

    def test_interactive_during_background_saturation(self, daemon, portals, dbus_con):
        language = xdp.get_portal_iface(dbus_con, LANGUAGE)
        sessions = [
            _create_session(dbus_con, LANGUAGE, "language.analyze")[1]
            for _ in range(16)
        ]
        _, other, _, _ = _create_session(dbus_con, LANGUAGE, "language.embed")
        daemon.stall = "StreamResponse"
        for session in sessions:
            language.StreamResponse(
                session.handle,
                "[]",
                dbus.Array([], signature="h"),
                {"execution_mode": "background"},
            )
        xdp.wait_for(lambda: len(daemon.calls["StreamResponse"]) >= 8)
        response = xdp.Request(dbus_con, language).call(
            "StreamEmbed", session_handle=other.handle, text="interactive", options={}
        )
        assert response is not None
        assert response.response == 0
        assert len(daemon.calls["StreamResponse"]) == 8
        daemon.release.set()
        xdp.wait_for(lambda: len(daemon.calls["StreamResponse"]) == 16)

    @pytest.mark.parametrize(
        "changed",
        [
            {"channels": 2},
            {"audio_base64": "AA=="},
            {"channels": 1.5},
            {"sample_format": 42},
            {"sample_rate": 24000.1},
        ],
    )
    def test_invalid_synthesis_chunk(self, daemon, portals, dbus_con, changed):
        speech, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.synthesize"
        )
        replies = daemon.replies

        def invalid_chunk(method, params):
            for index, reply in enumerate(replies(method, params)):
                if method == "StreamSynthesize" and index == 1:
                    reply["chunk"].update(changed)
                yield reply

        daemon.replies = invalid_chunk
        response = xdp.Request(dbus_con, speech).call(
            "StreamSynthesize", session_handle=session.handle, text="audio", options={}
        )
        assert response is not None
        assert response.response == 2
        assert response.results["error_name"] == "org.freedesktop.DBus.Error.Failed"
        assert "aileron.Inference.GenerationFailed" in response.results["error"]
        response = xdp.Request(dbus_con, speech).call(
            "Prewarm", session_handle=session.handle, options={}
        )
        assert response is not None
        assert response.response == 0

    @pytest.mark.parametrize("field", ["kind", "finish_reason"])
    def test_invalid_generation_field(self, daemon, portals, dbus_con, field):
        language, session, _, _ = _create_session(
            dbus_con, LANGUAGE, "language.analyze"
        )
        replies = daemon.replies

        def invalid_kind(method, params):
            for reply in replies(method, params):
                if method == "StreamResponse" and reply["event"]["kind"] == "completed":
                    reply["event"][field] = 42
                yield reply

        daemon.replies = invalid_kind
        response = xdp.Request(dbus_con, language).call(
            "StreamResponse",
            session_handle=session.handle,
            input_json="[]",
            media_fds=dbus.Array([], signature="h"),
            options={},
        )
        assert response is not None
        assert response.response == 2
        response = xdp.Request(dbus_con, language).call(
            "Prewarm", session_handle=session.handle, options={}
        )
        assert response is not None
        assert response.response == 0

    def test_overlapping_synthesis_error(self, daemon, portals, dbus_con):
        speech, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.synthesize"
        )
        daemon.stall = "StreamSynthesize"
        speech.StreamSynthesize(session.handle, "first", {})
        xdp.wait_for(lambda: bool(daemon.calls["StreamSynthesize"]))
        response = xdp.Request(dbus_con, speech).call(
            "StreamSynthesize", session_handle=session.handle, text="second", options={}
        )
        assert response is not None
        assert response.response == 2
        assert response.results["error_name"] == "org.freedesktop.DBus.Error.Failed"
        assert "aileron.Inference.InvalidInput" in response.results["error"]

    def test_cancel_reasoning_query(self, daemon, portals, dbus_con):
        language, session, _, _ = _create_session(
            dbus_con, LANGUAGE, "language.analyze"
        )
        daemon.stall = "GetReasoningCapabilities"
        request = xdp.Request(dbus_con, language)
        with _close_when(request, lambda: bool(daemon.calls[daemon.stall])):
            assert (
                request.call(
                    "GetReasoningCapabilities",
                    session_handle=session.handle,
                    options={},
                )
                is None
            )
        xdp.wait_for(
            lambda: (
                daemon.calls["CancelRequest"]
                == [{"session_id": "private-id", "request_number": 1}]
            )
        )
        # The old unary reply remains stalled while the next call completes.
        daemon.stall = None
        response = xdp.Request(dbus_con, language).call(
            "Prewarm", session_handle=session.handle, options={}
        )
        assert response is not None
        assert response.response == 0

    def test_private_session_id_not_in_errors(self, daemon, portals, dbus_con):
        language, session, _, _ = _create_session(
            dbus_con, LANGUAGE, "language.analyze"
        )
        daemon.failure = {
            "error": "aileron.Inference.SessionNotFound",
            "parameters": {"session_id": "private-id"},
        }
        response = xdp.Request(dbus_con, language).call(
            "Prewarm", session_handle=session.handle, options={}
        )
        assert response is not None
        assert response.response == 2
        assert response.results["error_name"] == "org.freedesktop.DBus.Error.Failed"
        assert "aileron.Inference.SessionNotFound" in response.results["error"]
        assert "private-id" not in str(response.results)

    def test_depth_rejects_dimensions_outside_dbus_int32(
        self, daemon, portals, dbus_con
    ):
        vision, session, _, _ = _create_session(dbus_con, VISION, "vision.depth")
        daemon.failure = {
            "parameters": {
                "depth": {
                    "width": 2**32,
                    "height": 1,
                    "values": [],
                    "unit": "meter",
                    "minimum": 0,
                    "maximum": 0,
                }
            }
        }
        fd = _new_memfd("depth", b"image")
        try:
            response = xdp.Request(dbus_con, vision).call(
                "StreamDepth",
                session_handle=session.handle,
                image_fd=dbus.types.UnixFd(fd),
                instructions="",
                options={},
            )
        finally:
            os.close(fd)
        assert response is not None
        assert response.response == 2

    @pytest.mark.parametrize("portal,use_case", MODALITIES)
    def test_availability_uses_daemon_socket(self, portals, dbus_con, portal, use_case):
        interface = xdp.get_portal_iface(dbus_con, portal)
        with _expect_dbus_error("org.freedesktop.DBus.Error.Failed"):
            interface.GetUseCaseAvailability(use_case, {})
        path = os.path.join(os.environ["XDG_RUNTIME_DIR"], "aileron.socket")
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as listener:
            listener.bind(path)
            listener.listen()
            listener.settimeout(4)
            calls = []

            def serve():
                for frames in (
                    [b'{"parameters":'],
                    [b'{"error":"aileron.Inference.ModelUnavailable"}\0'],
                    [b"invalid json\0"],
                    [
                        b'{"parameters":{"availability":{"is_available":true,',
                        b'"code":"available","reason":"socket reply"}}}\0',
                    ],
                ):
                    conn, _ = listener.accept()
                    with conn:
                        conn.settimeout(4)
                        data = bytearray()
                        while not data.endswith(b"\0"):
                            chunk = conn.recv(4096)
                            if not chunk:
                                return
                            data.extend(chunk)
                        calls.append(json.loads(data[:-1]))
                        for frame in frames:
                            conn.sendall(frame)

            worker = threading.Thread(target=serve)
            worker.start()
            try:
                with _expect_dbus_error("org.freedesktop.DBus.Error.Failed"):
                    interface.GetUseCaseAvailability(use_case, {})
                with _expect_dbus_error("org.freedesktop.DBus.Error.Failed"):
                    interface.GetUseCaseAvailability(use_case, {})
                response = xdp.Request(dbus_con, interface).call(
                    "CreateSession",
                    parent_window="",
                    use_case=use_case,
                    instructions="",
                    options={},
                )
                assert response is not None
                assert response.response == 2
                assert (
                    response.results["error_name"]
                    == "org.freedesktop.DBus.Error.Failed"
                )
                assert tuple(interface.GetUseCaseAvailability(use_case, {})) == (
                    True,
                    "available",
                    "socket reply",
                )
            finally:
                worker.join()
                os.unlink(path)
            assert calls[0]["method"] == "aileron.Inference.GetUseCaseAvailability"
            assert calls[0]["parameters"]["use_case"] == use_case

    @pytest.mark.parametrize(
        "required_templates,decision,expected",
        [
            (
                {
                    "access": {
                        "results": {
                            "choices": dbus.Array([("allow", "true")], signature="(ss)")
                        }
                    }
                },
                True,
                0,
            ),
            ({"access": {"results": {"allow": "false"}}}, False, 2),
            ({"access": {"response": 1}}, None, 1),
            ({"access": {"response": 2}}, None, 1),
            ({"access": {}}, None, 2),
            ({}, None, 2),
        ],
    )
    def test_prompt_decision(
        self,
        daemon,
        portals,
        dbus_con,
        xdp_app_info,
        required_templates,
        decision,
        expected,
    ):
        daemon.prompt = True
        response = xdp.Request(dbus_con, xdp.get_portal_iface(dbus_con, LANGUAGE)).call(
            "CreateSession",
            parent_window="wayland:test-parent",
            use_case="language.analyze",
            instructions="",
            options={},
        )
        assert response is not None
        assert response.response == expected
        if required_templates:
            ((_, args),) = xdp.get_mock_iface(dbus_con).GetMethodCalls("AccessDialog")
            assert args[1:3] == [xdp_app_info.app_id, "wayland:test-parent"]
            assert "Analyze text" in args[4]
            assert args[6]["choices"] == [("allow", "Allow access", [], "false")]
        if decision is False:
            assert response.results["error_name"] == ACCESS_DENIED
        writes = daemon.calls["SetAppPermission"]
        if decision is not None:
            assert [write["capability"] for write in writes] == ["language.generate"]
            assert [write["allowed"] for write in writes] == [decision]
        else:
            assert not writes
        assert len(daemon.calls["CreateSession"]) == (2 if decision else 1)

    @pytest.mark.parametrize(
        "required_templates", [{"access": {"results": {"allow": "false"}}}]
    )
    @pytest.mark.parametrize("method", ["StreamResponse", "StreamAnnotate"])
    def test_language_image_denial_precedes_media_dispatch(
        self, daemon, portals, dbus_con, xdp_app_info, method
    ):
        daemon.prompt = True
        daemon.permissions[(xdp_app_info.app_id, "language.generate")] = True
        interface, session, _, _ = _create_session(
            dbus_con, LANGUAGE, "language.summarize"
        )
        fd = _new_memfd("image", b"image")
        try:
            result = xdp.Request(dbus_con, interface).call(
                method,
                session_handle=session.handle,
                input_json='[{"type":"input_image","fd_index":0,"mime_type":"image/png"}]',
                media_fds=dbus.Array([dbus.types.UnixFd(fd)], signature="h"),
                options={},
            )
        finally:
            os.close(fd)
        assert result is not None
        assert result.results["error_name"] == ACCESS_DENIED
        assert not daemon.media
        assert not daemon.calls["StreamResponse"]
        for use_case in ("vision.describe", "vision.ocr"):
            result = xdp.Request(dbus_con, xdp.get_portal_iface(dbus_con, VISION)).call(
                "CreateSession",
                parent_window="",
                use_case=use_case,
                instructions="",
                options={},
            )
            assert result is not None
            assert result.results["error_name"] == ACCESS_DENIED
        assert [
            (p["capability"], p["allowed"]) for p in daemon.calls["SetAppPermission"]
        ] == [
            ("vision.image_to_text", False),
        ]

    @pytest.mark.parametrize("allow_speech", [False, True])
    def test_spoken_reply(self, daemon, portals, dbus_con, xdp_app_info, allow_speech):
        interface, session, _, _ = _create_session(
            dbus_con, LANGUAGE, "language.analyze"
        )
        daemon.prompt = True
        daemon.permissions[(xdp_app_info.app_id, "speech.synthesize")] = allow_speech
        request = xdp.Request(dbus_con, interface)
        with _record_signals(
            dbus_con, LANGUAGE, ("TokenReceived", "AudioReceived")
        ) as signals:
            response = request.call(
                "StreamSpokenResponse",
                session_handle=session.handle,
                input_json="[]",
                media_fds=dbus.Array([], signature="h"),
                options={},
            )
        assert response is not None
        if allow_speech:
            assert response.response == 0
            assert _payloads(signals["TokenReceived"], request, session) == [
                ("Hello", False),
                (" world", False),
                ("", True),
            ]
            assert _payloads(signals["AudioReceived"], request, session) == [
                (b"\x01\x00\x02\x00", 24000, 1, "s16le", False),
                (b"\x03\x00\x04\x00", 24000, 1, "s16le", False),
                (b"", 24000, 1, "s16le", True),
            ]
            [speech] = daemon.calls["StreamSynthesize"]
            assert speech["text"] == "Hello world"
            assert (
                speech["session_id"] != daemon.calls["StreamResponse"][0]["session_id"]
            )
            xdp.wait_for(
                lambda: {"session_id": speech["session_id"]}
                in daemon.calls["EndSession"]
            )
        else:
            assert response.results["error_name"] == ACCESS_DENIED
            assert not any(signals.values())
            assert not daemon.calls["StreamResponse"]
            assert not daemon.calls["StreamSynthesize"]
        _close_session(session)

    @pytest.mark.parametrize(
        "xdp_app_info",
        [
            xdp.AppInfoFlatpak(
                entitlements_version=1,
                entitlements=[f"org.freedesktop.portal.{LANGUAGE}"],
            )
        ],
        indirect=True,
    )
    def test_spoken_reply_requires_speech_entitlement(self, daemon, portals, dbus_con):
        interface, session, _, _ = _create_session(
            dbus_con, LANGUAGE, "language.analyze"
        )
        response = xdp.Request(dbus_con, interface).call(
            "StreamSpokenResponse",
            session_handle=session.handle,
            input_json="[]",
            media_fds=dbus.Array([], signature="h"),
            options={},
        )
        assert (
            response is not None
            and response.results["error_name"]
            == "org.freedesktop.portal.Error.NotAllowed"
        )
        assert len(daemon.calls["CreateSession"]) == 1
        assert not daemon.calls["StreamResponse"]
        _close_session(session)

    @pytest.mark.parametrize("phase", ["StreamResponse", "StreamSynthesize"])
    def test_cancel_spoken_reply(self, daemon, portals, dbus_con, phase):
        interface, session, _, _ = _create_session(
            dbus_con, LANGUAGE, "language.analyze"
        )
        request = xdp.Request(dbus_con, interface)
        params = dict(
            session_handle=session.handle,
            input_json="[]",
            media_fds=dbus.Array([], signature="h"),
        )
        daemon.stall = phase
        with _record_signals(dbus_con, LANGUAGE, ("AudioReceived",)) as signals:
            with _close_when(request, lambda: bool(daemon.calls[phase])):
                assert (
                    request.call("StreamSpokenResponse", **params, options={}) is None
                )
            active = daemon.calls[phase][0]
            xdp.wait_for(
                lambda: {
                    "session_id": active["session_id"],
                    "request_number": active["request_number"],
                }
                in daemon.calls["CancelRequest"]
            )
            daemon.release.set()
            next_request = xdp.Request(dbus_con, interface)
            reply = next_request.call("StreamSpokenResponse", **params, options={})
            assert reply is not None and reply.response == 0
            assert _payloads(signals["AudioReceived"], next_request, session)[-1][-1]
        _close_session(session)

    def test_cancel_annotation_decoder(self, daemon, portals, dbus_con, xdg_desktop_portal, xdp_bin_path):
        interface, session, _, _ = _create_session(dbus_con, LANGUAGE, "language.analyze")
        launcher = xdp_bin_path / "bwrap"
        real_launcher = launcher.resolve(strict=True)
        launcher.unlink()
        launcher.write_text(
            "#!/usr/bin/python3\n"
            "import os, socket, sys\n"
            "index = sys.argv.index('--dbus-fd') + 1\n"
            "control = socket.socket(fileno=int(sys.argv[index]))\n"
            "idle, peer = socket.socketpair()\n"
            "if os.fork() == 0:\n"
            "    idle.close()\n"
            "    while control.recv(4096):\n"
            "        pass\n"
            "    os._exit(0)\n"
            "control.close()\n"
            "peer.close()\n"
            "idle.set_inheritable(True)\n"
            "sys.argv[index] = str(idle.fileno())\n"
            f"os.execv({str(real_launcher)!r}, sys.argv)\n"
        )
        launcher.chmod(0o755)
        fd = _new_memfd("screenshot", SCREENSHOT_PNG)
        decoder = None

        def decoder_started():
            nonlocal decoder
            children = [xdg_desktop_portal.pid]
            while children:
                proc = Path("/proc") / str(children.pop())
                try:
                    if (proc / "comm").read_text().startswith("glycin-"):
                        decoder = os.pidfd_open(int(proc.name))
                        return True
                    for task in (proc / "task").iterdir():
                        children.extend(map(int, (task / "children").read_text().split()))
                except (FileNotFoundError, ProcessLookupError):
                    continue
            return False

        def annotate(request):
            return request.call(
                "StreamAnnotate",
                session_handle=session.handle,
                input_json='[{"type":"input_image","fd_index":0,"mime_type":"image/png"}]',
                media_fds=dbus.Array([dbus.types.UnixFd(fd)], signature="h"),
                options={},
            )

        try:
            request = xdp.Request(dbus_con, interface)
            with _close_when(request, decoder_started):
                assert annotate(request) is None
            exited = select.poll()
            exited.register(decoder, select.POLLIN)
            assert exited.poll(5000), "Closing the request left the screenshot decoder running"
            assert not daemon.calls["StreamResponse"]
            launcher.unlink()
            launcher.symlink_to(real_launcher)
            assert annotate(xdp.Request(dbus_con, interface)).response == 0
        finally:
            if decoder is not None:
                os.close(decoder)
            os.close(fd)
            _close_session(session)

    @pytest.mark.parametrize(
        "case", ["small", "size_limit", "too_large", "box", "truncated_png", "corrupt_pixels", "invalid_snapshot"]
    )
    def test_annotated_reply(self, daemon, portals, dbus_con, case):
        interface, session, _, _ = _create_session(
            dbus_con, LANGUAGE, "language.analyze"
        )
        png = SCREENSHOT_PNG
        if case == "corrupt_pixels":
            png = png.replace(b"IDAT\x78\x9c", b"IDAT\x00\x00")
        if case in ("size_limit", "too_large"):
            size = 7 * 1024 * 1024 + (case == "too_large")
            padding = bytes(size - len(png) - 12)
            chunk = b"vpAg" + padding
            png = (
                png[:-12]
                + len(padding).to_bytes(4, "big")
                + chunk
                + zlib.crc32(chunk).to_bytes(4, "big")
                + png[-12:]
            )
        fd = _new_memfd("screenshot", png[:33] if case == "truncated_png" else png)
        audio_fd = _new_memfd("audio", b"fixture")
        parts = [
            {"type": "input_audio", "fd_index": 1, "mime_type": "audio/wav"},
            {"type": "input_text", "text": "Highlight the control"},
            {"type": "input_image", "fd_index": 0, "mime_type": "Image/PnG"},
        ]
        if case == "box":
            daemon.annotation_regions[0]["xmax"] = 0
        if case == "invalid_snapshot":
            replies = daemon.replies

            def malformed_snapshot(method, params):
                for reply in replies(method, params):
                    if "snapshot_json" in reply.get("event", {}):
                        reply["event"]["snapshot_json"] = "{"
                    yield reply

            daemon.replies = malformed_snapshot
        try:
            request = xdp.Request(dbus_con, interface)
            with _record_signals(
                dbus_con, LANGUAGE, ("TokenReceived", "ImageReceived")
            ) as signals:
                response = request.call(
                    "StreamAnnotate",
                    session_handle=session.handle,
                    input_json=json.dumps(parts),
                    media_fds=dbus.Array([dbus.types.UnixFd(fd), dbus.types.UnixFd(audio_fd)], signature="h"),
                    options={},
                )
                assert response is not None
                if case in ("box", "too_large", "truncated_png", "corrupt_pixels", "invalid_snapshot"):
                    assert response.response == 2
                    assert not any(signals.values())
                    if case == "corrupt_pixels":
                        assert response.results["error"] == "Could not decode screenshot"
                    if case == "invalid_snapshot":
                        assert response.results["error"] == "Invalid annotation snapshot"
                    if case not in ("box", "invalid_snapshot"):
                        assert not daemon.calls["StreamResponse"]
                    return
                assert response.response == 0, response
                assert _payloads(signals["TokenReceived"], request, session) == [
                    ("Here is the highlighted control.", True)
                ]
                [(mime, output)] = _payloads(signals["ImageReceived"], request, session)
                assert mime == "image/svg+xml"
                with os.fdopen(output.take(), "rb") as image:
                    assert (
                        fcntl.fcntl(image, fcntl.F_GET_SEALS) & REQUIRED_SEALS
                        == REQUIRED_SEALS
                    )
                    svg = ET.parse(image).getroot()
                ns = "{http://www.w3.org/2000/svg}"
                href = svg.find(ns + "image").attrib[
                    "{http://www.w3.org/1999/xlink}href"
                ]
                assert href == "data:image/png;base64," + base64.b64encode(png).decode()
                rect = svg.find(ns + "rect").attrib
                assert [rect[k] for k in ("x", "y", "width", "height")] == [
                    "100",
                    "200",
                    "300",
                    "400",
                ]
            assert len(daemon.calls["EnableImageInput"]) == 1
            [annotation] = daemon.calls["StreamResponse"]
            assert json.loads(annotation["input_json"])[:-1] == parts
        finally:
            os.close(fd)
            os.close(audio_fd)
            _close_session(session)

    def test_mixed_media_checks_audio_after_image_consent(
        self, daemon, portals, dbus_con, xdp_app_info
    ):
        interface, session, _, _ = _create_session(
            dbus_con, LANGUAGE, "language.analyze"
        )
        image = {"type": "input_image", "fd_index": 0, "mime_type": "image/png"}
        audio = {"type": "input_audio", "fd_index": 1, "mime_type": "audio/wav"}
        fd = _new_memfd("media", b"fixture")
        daemon.prompt = True
        daemon.permissions[(xdp_app_info.app_id, "vision.image_to_text")] = True
        try:
            for parts, count, allow_audio in (
                ([image, image], 1, False),
                ([audio, image, audio], 2, False),
                ([audio, image, audio], 2, True),
            ):
                daemon.permissions[(xdp_app_info.app_id, "language.audio_input")] = (
                    allow_audio
                )
                response = xdp.Request(dbus_con, interface).call(
                    "StreamResponse",
                    session_handle=session.handle,
                    input_json=json.dumps([{"role": "user", "content": parts}]),
                    media_fds=dbus.Array(
                        [dbus.types.UnixFd(fd) for _ in range(count)], signature="h"
                    ),
                    options={},
                )
                assert response is not None
                if count == 2 and not allow_audio:
                    assert response.results["error_name"] == ACCESS_DENIED
                    assert len(daemon.calls["StreamResponse"]) == 1
                else:
                    assert response.response == 0
            daemon.permissions[(xdp_app_info.app_id, "vision.image_to_text")] = False
            denied = xdp.Request(dbus_con, interface).call(
                "StreamResponse",
                session_handle=session.handle,
                input_json=json.dumps([audio, image]),
                media_fds=dbus.Array(
                    [dbus.types.UnixFd(fd), dbus.types.UnixFd(fd)], signature="h"
                ),
                options={},
            )
            assert denied is not None
            assert denied.results["error_name"] == ACCESS_DENIED
            assert len(daemon.calls["StreamResponse"]) == 2
        finally:
            os.close(fd)
        assert len(daemon.calls["EnableImageInput"]) == 4
        assert len(daemon.calls["EnableAudioInput"]) == 2
        assert daemon.calls["EnableAudioInput"][0]["media_count"] == 2
        _close_session(session)

    @pytest.mark.parametrize("size", [0, 3, 32 * 1024 * 1024 + 4])
    def test_clip_lengths_checked_before_dispatch(
        self, daemon, portals, dbus_con, size
    ):
        interface, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.transcribe"
        )
        fd = os.memfd_create("clip", os.MFD_ALLOW_SEALING)
        try:
            os.ftruncate(fd, size)
            with _expect_dbus_error("org.freedesktop.portal.Error.InvalidArgument"):
                xdp.Request(dbus_con, interface).call(
                    "StreamTranscribeClips",
                    session_handle=session.handle,
                    audio_fds=dbus.Array(
                        [dbus.types.UnixFd(fd), dbus.types.UnixFd(fd)], signature="h"
                    ),
                    options={},
                )
            assert not daemon.calls["StreamTranscribeClips"]
        finally:
            os.close(fd)
            _close_session(session)

    @pytest.mark.parametrize("kind", ["SafetyRefusal", "ContextWindowExceeded"])
    def test_clip_error_preserves_type_without_backend_reason(
        self, daemon, portals, dbus_con, kind
    ):
        interface, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.transcribe"
        )
        fd = _new_memfd("clip", bytes(4))
        daemon.failure = {
            "error": f"aileron.Inference.{kind}",
            "parameters": {"reason": "clip 0: private runtime diagnostic"},
        }
        try:
            response = xdp.Request(dbus_con, interface).call(
                "StreamTranscribeClips",
                session_handle=session.handle,
                audio_fds=dbus.Array([dbus.types.UnixFd(fd)], signature="h"),
                options={},
            )
            assert response is not None
            assert (
                response.results["error_name"] == f"org.freedesktop.portal.Error.{kind}"
            )
            assert response.results["error"].startswith("clip 0:")
            assert "private" not in response.results["error"]
        finally:
            daemon.failure = None
            os.close(fd)
            _close_session(session)

    def test_independent_clip_results(self, daemon, portals, dbus_con):
        interface, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.transcribe"
        )
        request = xdp.Request(dbus_con, interface)
        fd = _new_memfd("clip", bytes(64))
        try:
            with _record_signals(
                dbus_con,
                SPOKEN_LANGUAGE,
                ["ClipTranscriptionReceived", "TranscriptionReceived"],
            ) as events:
                response = request.call(
                    "StreamTranscribeClips",
                    session_handle=session.handle,
                    audio_fds=dbus.Array(
                        [dbus.types.UnixFd(fd), dbus.types.UnixFd(fd)], signature="h"
                    ),
                    options={},
                )
                assert response is not None
                assert response.response == 0
                assert _payloads(
                    events["ClipTranscriptionReceived"], request, session
                ) == [(0, "hello", False), (0, " world", True), (1, "", True)]
                assert not events["TranscriptionReceived"]
            assert not daemon.calls["EnableImageInput"]
            assert not daemon.calls["EnableAudioInput"]
        finally:
            os.close(fd)
        _close_session(session)

    @pytest.mark.parametrize(
        "required_templates",
        [{"access": {"close-first": True, "results": {"allow": "true"}}}],
    )
    def test_closed_prompt_owner_leaves_waiter_usable(self, daemon, portals, dbus_con):
        daemon.prompt = True
        mock = xdp.get_mock_iface(dbus_con)
        interface = xdp.get_portal_iface(dbus_con, LANGUAGE)
        owner = xdp.Request(dbus_con, interface)
        interface.CreateSession(
            "", "language.summarize", "", {"handle_token": owner.handle_token}
        )
        xdp.wait_for(
            lambda: mock.GetMethodCalls("AccessDialog") or owner.response is not None
        )
        assert mock.GetMethodCalls("AccessDialog")
        with _close_when(
            owner, lambda: len(daemon.calls["CreateSession"]) == 2, wait_for_impl=True
        ):
            _, waiter, _, _ = _create_session(dbus_con, LANGUAGE, "language.translate")
        xdp.wait_for(lambda: owner.closed)
        assert len(daemon.calls["SetAppPermission"]) == 1
        assert daemon.calls["SetAppPermission"][0]["allowed"]
        _close_session(waiter)

    def test_language_measurement_and_schema_options(self, daemon, portals, dbus_con):
        interface, session, _, _ = _create_session(
            dbus_con, LANGUAGE, "language.analyze"
        )
        schema = '{"type":"object","properties":{"category":{"type":"string"}}}'
        options = {
            "response_schema": dbus.String(schema, variant_level=1),
            "maximum_response_tokens": dbus.Int64(128, variant_level=1),
        }
        media_fds = dbus.Array([], signature="h")
        fields = dbus.Array([], signature="(sssb)")
        tools = dbus.Array([], signature="(sss)")
        with _record_signals(
            dbus_con, LANGUAGE, ("TokenReceived", "GuidedSnapshotReceived")
        ) as signals:
            response = _call_as_session_owner(
                LANGUAGE,
                xdp.Request(dbus_con, interface),
                "MeasureRequest",
                session_handle=session.handle,
                input_json="Classify this message",
                media_fds=media_fds,
                guided=True,
                fields=fields,
                tools=tools,
                options=options.copy(),
            )
        assert response is not None
        assert response.response == 0
        assert response.results == {
            "input_tokens": dbus.Int64(42),
            "context_window_tokens": dbus.Int64(4096),
            "requested_output_tokens": dbus.Int64(128),
            "measurement_kind": "exact",
        }
        assert all(not events for events in signals.values())
        assert daemon.calls["MeasureRequest"][0]["options"]["response_schema"] == schema

        response = xdp.Request(dbus_con, interface).call(
            "StreamRespondGuided",
            session_handle=session.handle,
            prompt="Classify this message",
            media_fds=media_fds,
            fields=fields,
            tools=tools,
            options=options.copy(),
        )
        assert response is not None
        assert response.response == 0
        assert (
            daemon.calls["StreamRespondGuided"][0]["options"]["response_schema"]
            == schema
        )
        _close_session(session)

    def test_language_rejects_schema_for_unguided_measurement(
        self, daemon, portals, dbus_con
    ):
        interface, session, _, _ = _create_session(
            dbus_con, LANGUAGE, "language.analyze"
        )
        with _expect_dbus_error("org.freedesktop.DBus.Error.NotSupported"):
            xdp.Request(dbus_con, interface).call(
                "MeasureRequest",
                session_handle=session.handle,
                input_json="[]",
                media_fds=dbus.Array([], signature="h"),
                guided=False,
                fields=dbus.Array([], signature="(sssb)"),
                tools=dbus.Array([], signature="(sss)"),
                options={"response_schema": dbus.String("{}", variant_level=1)},
            )
        assert not daemon.calls["MeasureRequest"]
        _close_session(session)

    def test_cancel_measurement_retains_media_until_reply(
        self, daemon, portals, dbus_con
    ):
        interface, session, _, _ = _create_session(
            dbus_con, LANGUAGE, "language.analyze"
        )
        daemon.stall = "MeasureRequest"
        media = b"measurement media"
        fd = _new_memfd("cancelled-measurement-media", media)
        request = xdp.Request(dbus_con, interface)
        try:
            with _close_when(request, lambda: bool(daemon.calls["MeasureRequest"])):
                response = request.call(
                    "MeasureRequest",
                    session_handle=session.handle,
                    input_json='[{"type":"input_image","fd_index":0,"mime_type":"image/png"}]',
                    media_fds=dbus.Array([dbus.types.UnixFd(fd)], signature="h"),
                    guided=False,
                    fields=dbus.Array([], signature="(sssb)"),
                    tools=dbus.Array([], signature="(sss)"),
                    options={},
                )
        finally:
            os.close(fd)
        assert response is None
        xdp.wait_for(lambda: bool(daemon.calls["CancelActiveRequest"]))
        assert daemon.calls["CancelActiveRequest"] == [{"session_id": "private-id"}]
        assert not daemon.calls["CancelRequest"]
        daemon.release.set()
        xdp.wait_for(lambda: bool(daemon.media))
        _assert_media(daemon, media)
        response = xdp.Request(dbus_con, interface).call(
            "Prewarm", session_handle=session.handle, options={}
        )
        assert response is not None
        assert response.response == 0
        _close_session(session)

    @pytest.mark.parametrize("count", [None, "not an integer"])
    def test_optional_token_count(self, daemon, portals, dbus_con, count):
        language, session, _, _ = _create_session(
            dbus_con, LANGUAGE, "language.analyze"
        )
        replies = daemon.replies

        def usage_reply(method, params):
            for reply in replies(method, params):
                if method == "StreamResponse" and reply["event"]["kind"] == "completed":
                    reply["event"]["usage"] = {
                        "prompt_tokens": count,
                        "total_tokens": 5,
                    }
                yield reply

        daemon.replies = usage_reply
        response = xdp.Request(dbus_con, language).call(
            "StreamResponse",
            session_handle=session.handle,
            input_json="[]",
            media_fds=dbus.Array([], signature="h"),
            options={},
        )
        assert response is not None
        if count is None:
            assert response.response == 0
            assert response.results["usage"] == {"total_tokens": dbus.Int64(5)}
        else:
            assert response.response == 2

    @pytest.mark.parametrize("include_reasoning", [True, False])
    def test_language_reasoning_privacy_and_completion_metadata(
        self, daemon, portals, dbus_con, include_reasoning
    ):
        interface, session, _, _ = _create_session(
            dbus_con, LANGUAGE, "language.analyze"
        )
        other = _new_bus()
        other.set_exit_on_disconnect(False)
        try:
            with (
                _record_signals(
                    dbus_con, LANGUAGE, ("ReasoningReceived", "TokenReceived")
                ) as signals,
                _record_signals(
                    other, LANGUAGE, ("ReasoningReceived",)
                ) as other_signals,
            ):
                request = xdp.Request(dbus_con, interface)
                response = request.call(
                    "StreamResponse",
                    session_handle=session.handle,
                    input_json='[{"type":"input_text","text":"Hello"}]',
                    media_fds=dbus.Array([], signature="h"),
                    options={
                        "thinking": dbus.String("on", variant_level=1),
                        "include_reasoning": dbus.Boolean(
                            include_reasoning, variant_level=1
                        ),
                    },
                )
                assert response is not None
                assert response.response == 0
                assert _plain(response.results["usage"]) == {
                    "prompt_tokens": 10,
                    "completion_tokens": 5,
                    "total_tokens": 15,
                }
                assert response.results["finish_reason"] == "stop"
                assert _payloads(signals["TokenReceived"], request, session) == [
                    ("Hello", False),
                    (" world", False),
                    ("", True),
                ]
                if include_reasoning:
                    assert _payloads(
                        signals["ReasoningReceived"], request, session
                    ) == [("Private reasoning",)]
                else:
                    assert signals["ReasoningReceived"] == []
                other.get_object(BUS_NAME, DESKTOP_PATH).Ping(
                    dbus_interface="org.freedesktop.DBus.Peer"
                )
                assert other_signals["ReasoningReceived"] == []
                args = daemon.calls["StreamResponse"][0]
                assert "temperature" not in args["options"]
        finally:
            other.close()
            _close_session(session)

    def test_language_reasoning_capabilities(self, daemon, portals, dbus_con):
        interface, session, _, _ = _create_session(
            dbus_con, LANGUAGE, "language.analyze"
        )
        response = xdp.Request(dbus_con, interface).call(
            "GetReasoningCapabilities", session_handle=session.handle, options={}
        )
        assert response is not None
        assert response.response == 0
        assert _plain(response.results["thinking_modes"]) == ["auto", "on", "off"]
        assert response.results["reasoning_output"]
        other = _new_bus()
        try:
            with _expect_dbus_error(ACCESS_DENIED):
                xdp.Request(other, xdp.get_portal_iface(other, LANGUAGE)).call(
                    "GetReasoningCapabilities",
                    session_handle=session.handle,
                    options={},
                )
        finally:
            other.close()
            _close_session(session)

    def test_language_rejects_conflicting_reasoning(self, daemon, portals, dbus_con):
        interface, session, _, _ = _create_session(
            dbus_con, LANGUAGE, "language.analyze"
        )
        with _expect_dbus_error("org.freedesktop.DBus.Error.InvalidArgs"):
            xdp.Request(dbus_con, interface).call(
                "StreamResponse",
                session_handle=session.handle,
                input_json='[{"type":"input_text","text":"Hello"}]',
                media_fds=dbus.Array([], signature="h"),
                options={
                    "thinking": dbus.String("off", variant_level=1),
                    "reasoning_effort": dbus.String("high", variant_level=1),
                },
            )
        assert not daemon.calls["StreamResponse"]
        _close_session(session)

    def test_versions_and_depth_introspection(self, daemon, portals, dbus_con):
        for portal, version in ((LANGUAGE, 5), (SPOKEN_LANGUAGE, 2), (VISION, 1)):
            xdp.check_version(dbus_con, portal, version)

        portal = xdp.get_xdp_dbus_object(dbus_con)
        xml = portal.Introspect(dbus_interface="org.freedesktop.DBus.Introspectable")
        root = ET.fromstring(xml)
        language = root.find(
            "./interface[@name='org.freedesktop.portal.experimental.Language1']"
        )
        assert language is not None
        assert language.find("./method[@name='GetReasoningCapabilities']") is not None
        interface = root.find(
            "./interface[@name='org.freedesktop.portal.experimental.Vision1']"
        )
        assert interface is not None
        depth_signal = interface.find("./signal[@name='VisionDepthReceived']")
        assert depth_signal is not None
        assert [arg.get("type") for arg in depth_signal.findall("arg")] == [
            "o",
            "o",
            "(iiadsdd)",
            "b",
        ]

    @pytest.mark.parametrize("portal,use_case", MODALITIES)
    def test_supported_availability(
        self, daemon, portals, dbus_con, xdp_app_info, portal, use_case
    ):
        interface = xdp.get_portal_iface(dbus_con, portal)

        availability = interface.GetUseCaseAvailability(use_case, {})

        assert _plain(availability) == (True, "available", "available")
        assert daemon.calls["GetUseCaseAvailability"] == [
            {"app_id": xdp_app_info.app_id, "use_case": use_case}
        ]

    @pytest.mark.parametrize(
        "portal,use_case",
        (
            pytest.param(LANGUAGE, "speech.transcribe", id="language"),
            pytest.param(SPOKEN_LANGUAGE, "vision.describe", id="spoken-language"),
            pytest.param(VISION, "language.summarize", id="vision"),
        ),
    )
    def test_unsupported_availability_is_local(
        self, daemon, portals, dbus_con, portal, use_case
    ):
        interface = xdp.get_portal_iface(dbus_con, portal)

        availability = interface.GetUseCaseAvailability(use_case, {})

        available, code, reason = _plain(availability)
        assert available is False
        assert code == "unsupported_use_case"
        assert reason
        assert not daemon.calls.get("GetUseCaseAvailability")

    @pytest.mark.parametrize(
        "portal,use_case",
        (
            pytest.param(LANGUAGE, "language.unknown", id="language"),
            pytest.param(SPOKEN_LANGUAGE, "speech.unknown", id="spoken-language"),
            pytest.param(VISION, "vision.unknown", id="vision"),
        ),
    )
    def test_create_session_rejects_unsupported_use_case(
        self, daemon, portals, dbus_con, portal, use_case
    ):
        interface = xdp.get_portal_iface(dbus_con, portal)

        with _expect_dbus_error(INVALID_ARGUMENT):
            interface.CreateSession(
                "",
                use_case,
                "",
                dbus.Dictionary({}, signature="sv"),
            )

        assert not daemon.calls.get("CreateSession")

    @pytest.mark.parametrize("portal,use_case", MODALITIES)
    def test_create_session_forwarding_and_close(
        self, daemon, portals, dbus_con, xdp_app_info, portal, use_case
    ):
        parent_window = "x11:1"
        instructions = f"Instructions for {portal}"

        _, session, _, token = _create_session(
            dbus_con,
            portal,
            use_case,
            parent_window=parent_window,
            instructions=instructions,
        )

        expected_session = f"{DESKTOP_PATH}/session/{_sender_token(dbus_con)}/{token}"
        assert str(session.handle) == expected_session
        assert daemon.calls["CreateSession"] == [
            {
                "app_id": xdp_app_info.app_id,
                "use_case": use_case,
                "instructions": instructions,
            }
        ]

        _close_session(session)
        assert session.closed

    @pytest.mark.parametrize("portal,use_case", MODALITIES)
    def test_prewarm_forwards_loading(
        self, daemon, portals, dbus_con, portal, use_case
    ):
        interface, session, _, _ = _create_session(dbus_con, portal, use_case)

        with _record_signals(dbus_con, portal, ("ModelLoading",)) as signals:
            request = xdp.Request(dbus_con, interface)
            response = request.call(
                "Prewarm",
                session_handle=session.handle,
                options={},
            )

        assert response is not None
        assert response.response == 0
        assert daemon.calls["Prewarm"] == [{"session_id": "private-id"}]
        _assert_loading(signals["ModelLoading"], request, session)
        _close_session(session)

    def test_session_is_owned_by_calling_connection(self, daemon, portals, dbus_con):
        interface, session, _, _ = _create_session(
            dbus_con, LANGUAGE, "language.summarize"
        )
        other_bus = _new_bus()
        other_bus.set_exit_on_disconnect(False)

        try:
            other_interface = xdp.get_portal_iface(other_bus, LANGUAGE)
            with _expect_dbus_error(ACCESS_DENIED):
                xdp.Request(other_bus, other_interface).call(
                    "Prewarm",
                    session_handle=session.handle,
                    options={},
                )

            other_session = dbus.Interface(
                other_bus.get_object(BUS_NAME, session.handle, introspect=False),
                "org.freedesktop.portal.Session",
            )
            with _expect_dbus_error(ACCESS_DENIED):
                other_session.Close()
        finally:
            other_bus.close()

        assert not daemon.calls.get("Prewarm")
        response = xdp.Request(dbus_con, interface).call(
            "Prewarm",
            session_handle=session.handle,
            options={},
        )
        assert response is not None
        assert response.response == 0
        _close_session(session)

    def test_session_cannot_cross_modalities(self, daemon, portals, dbus_con):
        _, session, _, _ = _create_session(dbus_con, LANGUAGE, "language.summarize")
        spoken_language = xdp.get_portal_iface(dbus_con, SPOKEN_LANGUAGE)

        with _expect_dbus_error(ACCESS_DENIED):
            xdp.Request(dbus_con, spoken_language).call(
                "Prewarm",
                session_handle=session.handle,
                options={},
            )

        assert not daemon.calls.get("Prewarm")
        _close_session(session)

    def test_create_session_without_daemon(self, daemon, portals, dbus_con):
        os.unlink(daemon.server_address)
        language = xdp.get_portal_iface(dbus_con, LANGUAGE)
        response = xdp.Request(dbus_con, language).call(
            "CreateSession",
            parent_window="",
            use_case="language.analyze",
            instructions="",
            options={},
        )
        assert response is not None
        assert response.response == 2
        assert response.results["error_name"] == "org.freedesktop.DBus.Error.Failed"

    def test_retry_failed_session_close(self, daemon, portals, dbus_con):
        _, session, _, _ = _create_session(dbus_con, LANGUAGE, "language.analyze")
        daemon.failure = {"error": "org.varlink.service.MethodNotImplemented"}
        with _expect_dbus_error("org.freedesktop.DBus.Error.Failed"):
            session.session_interface.Close()
        daemon.failure = None
        session.session_interface.Close()
        assert daemon.calls["EndSession"] == [{"session_id": "private-id"}] * 2

    def test_owner_disconnect_closes_session(self, daemon, portals, dbus_con):
        owner_bus = _new_bus()
        owner_bus.set_exit_on_disconnect(False)
        _, session, _, _ = _create_session(owner_bus, LANGUAGE, "language.summarize")
        session_handle = str(session.handle)
        owner_bus.close()
        xdp.wait_for(
            lambda: daemon.calls["EndSession"] == [{"session_id": "private-id"}]
        )

        language = xdp.get_portal_iface(dbus_con, LANGUAGE)
        with _expect_dbus_error(ACCESS_DENIED):
            xdp.Request(dbus_con, language).call(
                "Prewarm",
                session_handle=session_handle,
                options={},
            )
        assert not daemon.calls.get("Prewarm")

    def test_language_stream_response_timing_and_signal_privacy(
        self, daemon, portals, dbus_con
    ):
        interface, session, _, _ = _create_session(
            dbus_con, LANGUAGE, "language.translate"
        )
        input_json = '[{"type":"input_image","fd_index":0,"mime_type":"image/png"}]'
        media = b"immutable media"
        options = {
            "maximum_response_tokens": dbus.Int64(64, variant_level=1),
            "temperature": dbus.Double(0.25, variant_level=1),
            "source_language_hint": dbus.String("en", variant_level=1),
            "target_language_hint": dbus.String("fr", variant_level=1),
            "execution_mode": dbus.String("background", variant_level=1),
        }
        other_bus = _new_bus()
        other_bus.set_exit_on_disconnect(False)

        try:
            with (
                _record_signals(
                    dbus_con, LANGUAGE, ("ModelLoading", "TokenReceived")
                ) as signals,
                _record_signals(
                    other_bus, LANGUAGE, ("ModelLoading", "TokenReceived")
                ) as other_signals,
            ):
                fd = _new_memfd("language-media", media)
                try:
                    request = xdp.Request(dbus_con, interface)
                    response = _call_as_session_owner(
                        LANGUAGE,
                        request,
                        "StreamResponse",
                        session_handle=session.handle,
                        input_json=input_json,
                        media_fds=dbus.Array([dbus.types.UnixFd(fd)], signature="h"),
                        options=options,
                    )
                finally:
                    os.close(fd)
                other_bus.get_object(BUS_NAME, DESKTOP_PATH).Ping(
                    dbus_interface="org.freedesktop.DBus.Peer"
                )
                assert other_signals["ModelLoading"] == []
                assert other_signals["TokenReceived"] == []
        finally:
            other_bus.close()

        assert response is not None
        assert response.response == 0
        args = daemon.calls["StreamResponse"][0]
        assert args["input_json"] == input_json
        _assert_media(daemon, media)
        assert args["options"] == {
            "maximum_response_tokens": 64,
            "temperature": 0.25,
            "source_language_hint": "en",
            "target_language_hint": "fr",
            "execution_mode": "background",
        }
        _assert_loading(signals["ModelLoading"], request, session)
        assert _payloads(signals["TokenReceived"], request, session) == [
            ("Hello", False),
            (" world", False),
            ("", True),
        ]
        _close_session(session)

    @pytest.mark.parametrize(
        "method",
        ("StreamRespondGuided", "StreamSubmitToolResultsGuided"),
    )
    def test_language_guided_streams(self, daemon, portals, dbus_con, method):
        interface, session, _, _ = _create_session(
            dbus_con, LANGUAGE, "language.analyze"
        )
        prompt = "Analyze this text"
        fields_value = [("summary", "string", "Short summary", True)]
        tools_value = [("tool-1", "Lookup", '{"type":"object"}')]
        results_value = [("call-1", "lookup result", '{"ok":true}')]
        fields = dbus.Array(
            [dbus.Struct(value, signature="sssb") for value in fields_value],
            signature="(sssb)",
        )
        tools = dbus.Array(
            [dbus.Struct(value, signature="sss") for value in tools_value],
            signature="(sss)",
        )
        results = dbus.Array(
            [dbus.Struct(value, signature="sss") for value in results_value],
            signature="(sss)",
        )
        options = {
            "maximum_response_tokens": dbus.Int64(32, variant_level=1),
            "temperature": dbus.Double(0.1, variant_level=1),
            "execution_mode": dbus.String("background", variant_level=1),
        }
        names = (
            "ModelLoading",
            "GuidedSnapshotReceived",
            "GuidedToolCallsReceived",
            "TokenReceived",
        )

        with _record_signals(dbus_con, LANGUAGE, names) as signals:
            request = xdp.Request(dbus_con, interface)
            kwargs = {
                "session_handle": session.handle,
                "prompt": prompt,
                "media_fds": dbus.Array([], signature="h"),
            }
            if method == "StreamSubmitToolResultsGuided":
                kwargs["results"] = results
            kwargs["fields"] = fields
            kwargs["tools"] = tools
            kwargs["options"] = options
            response = _call_as_session_owner(LANGUAGE, request, method, **kwargs)

        assert response is not None
        assert response.response == 0
        args = daemon.calls[method][0]
        assert args["prompt"] == prompt
        assert args["fields"] == [
            {
                "name": "summary",
                "kind": "string",
                "description": "Short summary",
                "required": True,
            }
        ]
        assert args["tools"] == [
            {
                "name": "tool-1",
                "description": "Lookup",
                "schema_json": '{"type":"object"}',
            }
        ]
        if method == "StreamSubmitToolResultsGuided":
            assert args["results"] == [
                {
                    "id": "call-1",
                    "content": "lookup result",
                    "content_json": '{"ok":true}',
                }
            ]
        assert not signals["TokenReceived"]
        assert response.results["finish_reason"] == "tool_calls"
        _assert_loading(signals["ModelLoading"], request, session)
        assert _payloads(signals["GuidedSnapshotReceived"], request, session) == [
            ('{"status":"working"}', False)
        ]
        assert _payloads(signals["GuidedToolCallsReceived"], request, session) == [
            ([("call-1", "tool-1", '{"value":"mock"}')], True)
        ]
        _close_session(session)

    @pytest.mark.parametrize("omit_calls", [True, False])
    def test_empty_guided_tool_calls(self, daemon, portals, dbus_con, omit_calls):
        language, session, _, _ = _create_session(
            dbus_con, LANGUAGE, "language.analyze"
        )
        replies = daemon.replies

        def empty_calls(method, params):
            for reply in replies(method, params):
                if (
                    method == "StreamRespondGuided"
                    and reply["event"]["kind"] == "tool_calls"
                ):
                    if omit_calls:
                        del reply["event"]["tool_calls"]
                    else:
                        reply["event"]["tool_calls"] = None
                yield reply

        daemon.replies = empty_calls
        with _record_signals(
            dbus_con, LANGUAGE, ("GuidedToolCallsReceived",)
        ) as signals:
            request = xdp.Request(dbus_con, language)
            response = request.call(
                "StreamRespondGuided",
                session_handle=session.handle,
                prompt="test",
                media_fds=dbus.Array([], signature="h"),
                fields=dbus.Array([], signature="(sssb)"),
                tools=dbus.Array([], signature="(sss)"),
                options={},
            )
        assert response is not None
        assert response.response == 0
        assert _payloads(signals["GuidedToolCallsReceived"], request, session) == [
            ([], True)
        ]

    def test_language_stream_classify(self, daemon, portals, dbus_con):
        interface, session, _, _ = _create_session(
            dbus_con, LANGUAGE, "language.classify"
        )
        questions = json.dumps(
            {"urgent": {"type": "noul", "instructions": "Is it urgent?"}}
        )
        too_many_choices = {
            "type": "choice",
            "instructions": "Pick",
            "criteria": dict.fromkeys(map(str, range(53))),
        }
        for text, invalid_questions in [
            (" ", questions),
            ("test", json.dumps({"q": too_many_choices})),
            ("test", "{"),
            ("test", "[]"),
            ("test", "{}"),
            ("test", '{"urgent":null}'),
            (
                "test",
                '{"q":{"type":"choice","instructions":"Pick","criteria":{"a":2,"b":null}}}',
            ),
        ]:
            with _expect_dbus_error(INVALID_ARGUMENT):
                interface.StreamClassify(session.handle, text, invalid_questions, {})
        assert not daemon.calls["StreamClassify"]
        response = xdp.Request(dbus_con, interface).call(
            "StreamClassify",
            session_handle=session.handle,
            text="Reply immediately",
            questions_json=questions,
            options={},
        )
        assert response is not None
        assert response.response == 0
        assert json.loads(response.results["answers_json"]) == {
            "urgent": {"type": "noul", "noul": 0.95}
        }
        assert daemon.calls["StreamClassify"][0]["questions_json"] == questions
        with _expect_dbus_error(INVALID_ARGUMENT):
            interface.StreamResponse(
                session.handle, "[]", dbus.Array([], signature="h"), {}
            )
        assert not daemon.calls["StreamResponse"]
        _close_session(session)
        with _expect_dbus_error(ACCESS_DENIED):
            interface.StreamClassify(session.handle, "test", questions, {})
        assert len(daemon.calls["StreamClassify"]) == 1

    def test_language_stream_embed(self, daemon, portals, dbus_con):
        interface, session, _, _ = _create_session(dbus_con, LANGUAGE, "language.embed")

        with _record_signals(
            dbus_con, LANGUAGE, ("ModelLoading", "EmbeddingReceived")
        ) as signals:
            request = xdp.Request(dbus_con, interface)
            response = _call_as_session_owner(
                LANGUAGE,
                request,
                "StreamEmbed",
                session_handle=session.handle,
                text="Embed this",
                options={
                    "execution_mode": dbus.String("background", variant_level=1),
                },
            )

        assert response is not None
        assert response.response == 0
        assert daemon.calls["StreamEmbed"] == [
            {
                "session_id": "private-id",
                "request_number": 1,
                "text": "Embed this",
                "options": {"execution_mode": "background"},
            }
        ]
        _assert_loading(signals["ModelLoading"], request, session)
        assert _payloads(signals["EmbeddingReceived"], request, session) == [
            ([0.25, 0.75], "pipeline-1", True)
        ]
        _close_session(session)

    def test_spoken_language_stream_transcribe(self, daemon, portals, dbus_con):
        interface, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.transcribe"
        )
        audio = b"mock f32le audio"

        with _record_signals(
            dbus_con,
            SPOKEN_LANGUAGE,
            ("ModelLoading", "TranscriptionReceived"),
        ) as signals:
            fd = _new_memfd("speech-audio", audio)
            try:
                request = xdp.Request(dbus_con, interface)
                response = _call_as_session_owner(
                    SPOKEN_LANGUAGE,
                    request,
                    "StreamTranscribe",
                    session_handle=session.handle,
                    audio_fd=dbus.types.UnixFd(fd),
                    options={
                        "source_language_hint": dbus.String("de", variant_level=1),
                        "execution_mode": dbus.String("background", variant_level=1),
                    },
                )
            finally:
                os.close(fd)

        assert response is not None
        assert response.response == 0
        _assert_media(daemon, audio)
        assert daemon.calls["StreamTranscribe"][0]["options"] == {
            "source_language_hint": "de",
            "execution_mode": "background",
        }
        _assert_loading(signals["ModelLoading"], request, session)
        assert _payloads(signals["TranscriptionReceived"], request, session) == [
            ("hello", False),
            ("", True),
        ]
        _close_session(session)

    def test_spoken_language_stream_synthesize(self, daemon, portals, dbus_con):
        interface, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.synthesize"
        )

        with _record_signals(
            dbus_con, SPOKEN_LANGUAGE, ("ModelLoading", "AudioReceived")
        ) as signals:
            request = xdp.Request(dbus_con, interface)
            response = _call_as_session_owner(
                SPOKEN_LANGUAGE,
                request,
                "StreamSynthesize",
                session_handle=session.handle,
                text="Hello.",
                options={
                    "voice_id": dbus.String("voice-1", variant_level=1),
                    "language_hint": dbus.String("en", variant_level=1),
                    "execution_mode": dbus.String("background", variant_level=1),
                },
            )

        assert response is not None
        assert response.response == 0
        assert daemon.calls["StreamSynthesize"] == [
            {
                "session_id": "private-id",
                "request_number": 1,
                "text": "Hello.",
                "options": {
                    "voice_id": "voice-1",
                    "language_hint": "en",
                    "execution_mode": "background",
                },
            }
        ]
        _assert_loading(signals["ModelLoading"], request, session)
        assert _payloads(signals["AudioReceived"], request, session) == [
            (b"\x01\x00\x02\x00", 24000, 1, "s16le", False),
            (b"\x03\x00\x04\x00", 24000, 1, "s16le", False),
            (b"", 24000, 1, "s16le", True),
        ]
        _close_session(session)

    @pytest.mark.parametrize(
        "method,use_case,signal_name,expected_payloads", VISION_STREAMS
    )
    def test_vision_streams(
        self,
        daemon,
        portals,
        dbus_con,
        method,
        use_case,
        signal_name,
        expected_payloads,
    ):
        interface, session, _, _ = _create_session(dbus_con, VISION, use_case)
        image = b"\x89PNG\r\n\x1a\nmock image"
        instructions = f"{method} instructions"
        options, _ = _vision_options(method)

        with _record_signals(
            dbus_con, VISION, ("ModelLoading", signal_name)
        ) as signals:
            fd = _new_memfd("vision-image", image)
            try:
                request = xdp.Request(dbus_con, interface)
                response = _call_as_session_owner(
                    VISION,
                    request,
                    method,
                    session_handle=session.handle,
                    image_fd=dbus.types.UnixFd(fd),
                    instructions=instructions,
                    options=options,
                )
            finally:
                os.close(fd)

        assert response is not None
        assert response.response == 0
        args = daemon.calls[method][0]
        _assert_media(daemon, image)
        assert args["instructions"] == instructions
        assert args["options"]["execution_mode"] == "background"
        _assert_loading(signals["ModelLoading"], request, session)
        assert _payloads(signals[signal_name], request, session) == expected_payloads
        _close_session(session)

    @pytest.mark.parametrize(
        "method,wrong_use_case",
        (
            pytest.param("StreamDescribe", "vision.ocr", id="describe"),
            pytest.param("StreamOcr", "vision.describe", id="ocr"),
            pytest.param("StreamDetect", "vision.describe", id="detect"),
            pytest.param("StreamSegment", "vision.describe", id="segment"),
            pytest.param("StreamDepth", "vision.describe", id="depth"),
        ),
    )
    def test_vision_streams_require_exact_use_case(
        self, daemon, portals, dbus_con, method, wrong_use_case
    ):
        interface, session, _, _ = _create_session(dbus_con, VISION, wrong_use_case)
        fd = _new_memfd("wrong-vision-use-case", b"image")
        try:
            with _expect_dbus_error(INVALID_ARGUMENT):
                xdp.Request(dbus_con, interface).call(
                    method,
                    session_handle=session.handle,
                    image_fd=dbus.types.UnixFd(fd),
                    instructions="",
                    options={},
                )
        finally:
            os.close(fd)

        assert not daemon.calls.get(method)
        _close_session(session)

    def test_invalid_execution_mode(self, daemon, portals, dbus_con):
        interface, session, _, _ = _create_session(dbus_con, LANGUAGE, "language.embed")

        with _expect_dbus_error(INVALID_ARGUMENT):
            xdp.Request(dbus_con, interface).call(
                "StreamEmbed",
                session_handle=session.handle,
                text="text",
                options={
                    "execution_mode": dbus.String("batch", variant_level=1),
                },
            )

        assert not daemon.calls.get("StreamEmbed")
        _close_session(session)

    @pytest.mark.parametrize(
        "portal,use_case,method,kwargs",
        (
            pytest.param(
                LANGUAGE,
                "language.summarize",
                "StreamEmbed",
                {"text": "text"},
                id="language",
            ),
            pytest.param(
                SPOKEN_LANGUAGE,
                "speech.transcribe",
                "StreamSynthesize",
                {"text": "text"},
                id="spoken-language",
            ),
        ),
    )
    def test_stream_method_rejects_wrong_use_case(
        self, daemon, portals, dbus_con, portal, use_case, method, kwargs
    ):
        interface, session, _, _ = _create_session(dbus_con, portal, use_case)

        with _expect_dbus_error(INVALID_ARGUMENT):
            xdp.Request(dbus_con, interface).call(
                method,
                session_handle=session.handle,
                **kwargs,
                options={},
            )

        assert not daemon.calls.get(method)
        _close_session(session)

    def test_segment_rejects_wrong_prompt_type(self, daemon, portals, dbus_con):
        interface, session, _, _ = _create_session(dbus_con, VISION, "vision.segment")
        fd = _new_memfd("segment-wrong-option", b"image")
        try:
            with _expect_dbus_error(INVALID_ARGUMENT):
                xdp.Request(dbus_con, interface).call(
                    "StreamSegment",
                    session_handle=session.handle,
                    image_fd=dbus.types.UnixFd(fd),
                    instructions="",
                    options={
                        "point_prompts": dbus.String("not an array", variant_level=1),
                    },
                )
        finally:
            os.close(fd)

        assert not daemon.calls.get("StreamSegment")
        _close_session(session)

    @pytest.mark.parametrize(
        "text,options",
        [
            ("\u2003", {}),
            ("a" * 16385, {}),
            ("audio", {"voice_id": "é" * 65}),
            ("audio", {"language_hint": "x" * 65}),
        ],
        ids=["blank", "long-text", "long-voice", "long-language"],
    )
    def test_synthesis_input_failure(self, daemon, portals, dbus_con, text, options):
        speech, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.synthesize"
        )
        with _record_signals(dbus_con, SPOKEN_LANGUAGE, ("ModelLoading",)) as signals:
            response = xdp.Request(dbus_con, speech).call(
                "StreamSynthesize",
                session_handle=session.handle,
                text=text,
                options=dict(options),
            )
        assert response is not None
        assert response.response == 2
        assert response.results["error_name"] == "org.freedesktop.DBus.Error.Failed"
        assert "aileron.Inference.InvalidInput" in response.results["error"]
        assert not signals["ModelLoading"]
        assert not daemon.calls["StreamSynthesize"]

    def test_synthesize_rejects_empty_text(self, daemon, portals, dbus_con):
        interface, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.synthesize"
        )

        with _expect_dbus_error(INVALID_ARGUMENT):
            xdp.Request(dbus_con, interface).call(
                "StreamSynthesize",
                session_handle=session.handle,
                text="",
                options={},
            )

        assert not daemon.calls.get("StreamSynthesize")
        _close_session(session)

    def test_stream_rejects_unsealable_file(self, daemon, portals, dbus_con, tmp_path):
        interface, session, _, _ = _create_session(dbus_con, VISION, "vision.describe")
        path = tmp_path / "image.png"
        path.write_bytes(b"image")
        fd = os.open(path, os.O_RDONLY)
        try:
            with _expect_dbus_error(INVALID_ARGUMENT) as error:
                xdp.Request(dbus_con, interface).call(
                    "StreamDescribe",
                    session_handle=session.handle,
                    image_fd=dbus.types.UnixFd(fd),
                    instructions="",
                    options={},
                )
            assert error.value.get_dbus_message() == "Invalid file descriptor"
        finally:
            os.close(fd)

        assert not daemon.calls.get("StreamDescribe")
        _close_session(session)

    @pytest.mark.parametrize("portal,use_case", MODALITIES)
    def test_session_create_failure(self, daemon, portals, dbus_con, portal, use_case):
        daemon.failure = {
            "error": "aileron.Inference.PermissionDenied",
            "parameters": {},
        }
        response = xdp.Request(dbus_con, xdp.get_portal_iface(dbus_con, portal)).call(
            "CreateSession",
            parent_window="",
            use_case=use_case,
            instructions="",
            options={},
        )
        assert response is not None
        assert response.response == 2
        assert response.results["error_name"] == ACCESS_DENIED
        assert response.results["error"] == "Model permission denied"
        assert not daemon.calls["EndSession"]

    def test_cancel_during_session_creation(self, daemon, portals, dbus_con):
        daemon.stall = "CreateSession"
        request = xdp.Request(dbus_con, xdp.get_portal_iface(dbus_con, LANGUAGE))
        with _close_when(request, lambda: bool(daemon.calls["CreateSession"])):
            response = request.call(
                "CreateSession",
                parent_window="",
                use_case="language.analyze",
                instructions="",
                options={},
            )
        assert response is None
        daemon.release.set()
        xdp.wait_for(lambda: bool(daemon.calls["EndSession"]))
        assert daemon.calls["EndSession"] == [{"session_id": "private-id"}]

    def test_disconnect_during_session_creation(self, daemon, portals):
        daemon.stall = "CreateSession"
        owner = _new_bus()
        owner.set_exit_on_disconnect(False)
        interface = xdp.get_portal_iface(owner, LANGUAGE)
        interface.CreateSession(
            "", "language.analyze", "", dbus.Dictionary({}, signature="sv")
        )
        xdp.wait_for(lambda: bool(daemon.calls["CreateSession"]))
        owner.close()
        daemon.release.set()
        xdp.wait_for(lambda: bool(daemon.calls["EndSession"]))
        assert daemon.calls["EndSession"] == [{"session_id": "private-id"}]

    def test_session_close_cancels_clip_batch(self, daemon, portals, dbus_con):
        interface, session, _, _ = _create_session(
            dbus_con, SPOKEN_LANGUAGE, "speech.transcribe"
        )
        daemon.stall = "StreamTranscribeClips"
        fd = _new_memfd("pending", bytes(4))
        try:
            with _close_when(
                session, lambda: bool(daemon.calls["StreamTranscribeClips"])
            ):
                response = xdp.Request(dbus_con, interface).call(
                    "StreamTranscribeClips",
                    session_handle=session.handle,
                    audio_fds=dbus.Array([dbus.types.UnixFd(fd)], signature="h"),
                    options={},
                )
            assert response is not None
            assert response.response == 1
            assert (
                response.results["error_name"]
                == "org.freedesktop.portal.Error.Cancelled"
            )
        finally:
            daemon.release.set()
            os.close(fd)

    @pytest.mark.parametrize("close_session", [True, False])
    def test_cancel_stalled_stream(self, daemon, portals, dbus_con, close_session):
        interface, session, _, _ = _create_session(
            dbus_con, LANGUAGE, "language.analyze"
        )
        daemon.stall = "StreamResponse"
        request = xdp.Request(dbus_con, interface)
        with _close_when(
            session if close_session else request,
            lambda: bool(daemon.calls["StreamResponse"]),
        ):
            response = request.call(
                "StreamResponse",
                session_handle=session.handle,
                input_json="[]",
                media_fds=dbus.Array([], signature="h"),
                options={},
            )
        if close_session:
            assert response is not None
            assert response.response == 1
            xdp.wait_for(lambda: bool(daemon.calls["EndSession"]))
        else:
            assert response is None
            xdp.wait_for(lambda: bool(daemon.calls["CancelRequest"]))
            response = xdp.Request(dbus_con, interface).call(
                "Prewarm", session_handle=session.handle, options={}
            )
            assert response is not None
            assert response.response == 0
