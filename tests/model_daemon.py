# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
"""A request-scoped Varlink peer for the public model portal tests."""

import base64
import fcntl
import json
import socketserver
import threading
from collections import defaultdict


class ModelDaemon(socketserver.ThreadingUnixStreamServer):
    daemon_threads = True

    def __init__(self, address):
        super().__init__(address, Handler)
        self.calls = defaultdict(list)
        self.media = []
        self.stall = None
        self.release = threading.Event()
        self.failure = None
        self.prompt = False
        self.session_lock = threading.Lock()
        self.session_count = 0
        self.session_apps = {}
        self.permissions = {}
        self.annotation_regions = [{"ymin": 200, "xmin": 100, "ymax": 600, "xmax": 400}]

    def replies(self, method, params):
        if method == "GetUseCaseAvailability":
            yield {
                "availability": {
                    "is_available": True,
                    "code": "available",
                    "reason": "available",
                }
            }
        elif method in ("CreateSession", "CreateSpokenReply"):
            with self.session_lock:
                self.session_count += 1
                index = self.session_count
                session_id = "private-id" if index == 1 else f"private-{index}"
                self.session_apps[session_id] = params["app_id"]
            yield {
                "session_id": session_id,
                "profile_id": "profile",
                "request_scoped_cancellation": True,
            }
        elif method == "GetReasoningCapabilities":
            yield {
                "capabilities": {
                    "thinking_modes": ["auto", "on", "off"],
                    "reasoning_efforts": [],
                    "reasoning_output": True,
                }
            }
        elif method == "MeasureRequest":
            assert "request_number" not in params
            yield {
                "measurement": {
                    "input_tokens": 42,
                    "context_window_tokens": 4096,
                    "requested_output_tokens": params["options"].get(
                        "maximum_response_tokens", 512
                    ),
                    "measurement_kind": "exact",
                }
            }
        elif method == "StreamResponse" and "response_schema" in params["options"]:
            snapshot = {
                "answer": "Here is the highlighted control.",
                "regions": self.annotation_regions,
            }
            yield {"event": {"kind": "snapshot", "snapshot_json": json.dumps(snapshot)}}
            yield {"event": {"kind": "completed", "finish_reason": "stop"}}
        elif method == "StreamResponse":
            for kind, text in [
                ("reasoning", "Private reasoning"),
                ("answer", "Hello"),
                ("answer", " world"),
            ]:
                yield {"event": {"kind": kind, "text": text}}
            yield {
                "event": {
                    "kind": "completed",
                    "finish_reason": "stop",
                    "usage": {
                        "prompt_tokens": 10,
                        "completion_tokens": 5,
                        "total_tokens": 15,
                    },
                }
            }
        elif method.endswith("Guided"):
            yield {"event": {"kind": "answer", "text": "partial text"}}
            yield {
                "event": {"kind": "snapshot", "snapshot_json": '{"status":"working"}'}
            }
            yield {"event": {"kind": "snapshot", "snapshot_json": '{"status":"done"}'}}
            yield {
                "event": {
                    "kind": "tool_calls",
                    "tool_calls": [
                        {
                            "id": "call-1",
                            "name": "tool-1",
                            "arguments_json": '{"value":"mock"}',
                        }
                    ],
                }
            }
            yield {"event": {"kind": "completed", "finish_reason": "tool_calls"}}
        elif method == "StreamEmbed":
            yield {"embedding": [0.25, 0.75], "embedding_pipeline_id": "pipeline-1"}
        elif method == "StreamClassify":
            yield {"answers_json": '{"urgent":{"type":"noul","noul":0.95}}'}
        elif method == "StreamTranscribeClips":
            yield {"clip_index": 0, "token": "hello", "clip_done": False}
            yield {"clip_index": 0, "token": " world", "clip_done": True}
            yield {"clip_index": 1, "token": "", "clip_done": True}
        elif method in ("StreamDescribe", "StreamOcr", "StreamTranscribe"):
            yield {
                "token": {
                    "StreamDescribe": "A cat.",
                    "StreamOcr": "CAT",
                    "StreamTranscribe": "hello",
                }[method]
            }
            yield {"token": ""}
        elif method == "StreamSynthesize":
            for audio in (b"\x01\x00\x02\x00", b"\x03\x00\x04\x00", b""):
                yield {
                    "chunk": {
                        "sample_rate": 24000,
                        "channels": 1,
                        "sample_format": "s16le",
                        "audio_base64": base64.b64encode(audio).decode(),
                    }
                }
        elif method in ("StreamDetect", "StreamSegment"):
            record = {
                "label": "cat",
                "confidence": 0.9,
                "x": 0.1,
                "y": 0.2,
                "width": 0.3,
                "height": 0.4,
            }
            if method == "StreamDetect":
                yield {"detections": [record]}
            else:
                yield {
                    "masks": [
                        dict(
                            record,
                            confidence=0.8,
                            mask_base64="AA==",
                            mask_width=2,
                            mask_height=2,
                        )
                    ]
                }
        elif method == "StreamDepth":
            yield {
                "depth": {
                    "width": 2,
                    "height": 1,
                    "values": [1.0, 2.0],
                    "unit": "meter",
                    "minimum": 1.0,
                    "maximum": 2.0,
                }
            }
        elif method == "GetAppPermission":
            decision = self.permissions.get((params["app_id"], params["capability"]))
            yield {} if decision is None else {"allowed": decision}
        elif method in (
            "EndSession",
            "CancelActiveRequest",
            "CancelRequest",
            "Prewarm",
            "EnableImageInput",
            "EnableAudioInput",
            "SetAppPermission",
        ):
            yield {}
        else:
            raise AssertionError(method)


class Handler(socketserver.BaseRequestHandler):
    def handle(self):
        server = self.server
        assert isinstance(server, ModelDaemon)
        data = bytearray()
        while not data.endswith(b"\0"):
            chunk = self.request.recv(4096)
            if not chunk:
                return
            data.extend(chunk)
        call = json.loads(data[:-1])
        interface, method = call["method"].rsplit(".", 1)
        assert interface == (
            "aileron.Permissions"
            if method in ("SetAppPermission", "GetAppPermission")
            else "aileron.Inference"
        )
        assert bool(call.get("more")) == method.startswith("Stream")
        params = call["parameters"]
        server.calls[method].append(params)
        if server.stall == method:
            server.release.wait()
        paths = list(params.get("media_paths", []))
        paths.extend(
            params[key] for key in ("audio_path", "image_path") if key in params
        )
        for path in paths:
            with open(path, "rb") as media:
                server.media.append(
                    (media.read(), fcntl.fcntl(media, fcntl.F_GET_SEALS))
                )
        replies: list[dict[str, object]]
        decision: bool | None = True
        if server.prompt and method in (
            "CreateSession",
            "CreateSpokenReply",
            "EnableImageInput",
            "EnableAudioInput",
        ):
            if method == "CreateSession":
                app_id, capability = params["app_id"], params["use_case"]
                if (
                    capability.startswith("language.")
                    and capability != "language.embed"
                ):
                    capability = "language.generate"
                elif capability in ("vision.describe", "vision.ocr"):
                    capability = "vision.image_to_text"
            elif method == "CreateSpokenReply":
                app_id, capability = params["app_id"], "speech.synthesize"
            else:
                app_id, capability = (
                    server.session_apps[params["session_id"]],
                    (
                        "vision.image_to_text"
                        if method == "EnableImageInput"
                        else "language.audio_input"
                    ),
                )
            decision = server.permissions.get((app_id, capability))
        if method == "SetAppPermission":
            server.permissions[(params["app_id"], params["capability"])] = params[
                "allowed"
            ]
        if decision is not True:
            replies = [
                {
                    "error": "aileron.Inference.PermissionPromptRequired"
                    if decision is None
                    else "aileron.Inference.PermissionDenied",
                    "parameters": {"app_id": app_id, "capability": capability},
                }
            ]
        elif server.failure:
            replies = [server.failure]
        else:
            results = list(server.replies(method, params))
            replies = [
                {"parameters": result, "continues": index < len(results) - 1}
                for index, result in enumerate(results)
            ]
        for reply in replies:
            try:
                self.request.sendall(json.dumps(reply).encode() + b"\0")
            except (BrokenPipeError, ConnectionResetError):
                return
