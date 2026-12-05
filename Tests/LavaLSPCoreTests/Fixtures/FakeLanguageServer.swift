// Compiled into the test bundle so it needs no SwiftPM resource declaration.
enum FakeLanguageServer {
    static let script = #"""
import json
import os
import sys

mode = sys.argv[1]
stdin = sys.stdin.buffer
stdout = sys.stdout.buffer
seen = []
waiting = set()
held_diagnostic = None
pulled = []
answers = {}
shutting_down = False

def read():
    headers = {}
    while (line := stdin.readline()) != b"\r\n":
        if not line:
            return None
        key, value = line.split(b":", 1)
        headers[key.lower()] = value.strip()
    return json.loads(stdin.read(int(headers[b"content-length"])))

def send(**fields):
    data = json.dumps(dict(jsonrpc="2.0", **fields)).encode()
    stdout.write(("Content-Length: %d\r\n\r\n" % len(data)).encode() + data)
    stdout.flush()

def reply(result):
    send(id=message["id"], result=result)

def notify(method, params):
    send(method=method, params=params)

while (message := read()) is not None:
    method = message.get("method")
    params = message.get("params")
    if method is None and str(message["id"]) == "20":
        notify("fake/configured", message.get("result"))
    elif method is None:
        answers[str(message["id"])] = message.get("result", message.get("error"))
        if len(answers) == 5:
            notify("fake/answers", answers)
    elif method == "initialize":
        assert params["rootUri"].startswith("file:///")
        assert params["initializationOptions"] == {"test": True}
        assert params["capabilities"]["general"]["positionEncodings"] == ["utf-8", "utf-16"]
        sync = {"openClose": True, "change": 2, "save": {"includeText": True}}
        if mode == "full":
            sync = 1
        caps = {"textDocumentSync": sync, "semanticTokensProvider": {
            "legend": {"tokenTypes": ["variable"], "tokenModifiers": ["readonly"]},
            "full": {"delta": True}}}
        if mode != "full":
            caps["positionEncoding"] = "utf-8"
        if mode == "pull":
            assert params["capabilities"]["workspace"]["diagnostics"]["refreshSupport"]
            caps["diagnosticProvider"] = {"identifier": "fake", "interFileDependencies": True}
        reply({"capabilities": caps})
    elif method == "initialized":
        sys.stderr.write("x" * 80000 + "\nready\n")
        sys.stderr.flush()
        send(id=10, method="workspace/configuration",
             params={"items": [{"section": "editor.option"}, {"section": "missing"}, {}]})
        send(id="register", method="client/registerCapability", params={"registrations": []})
        send(id=11, method="window/workDoneProgress/create", params={"token": "fake"})
        send(id="unknown", method="fake/unknown")
        send(id="unregister", method="client/unregisterCapability")
    elif method in ["textDocument/didOpen", "textDocument/didChange",
                    "textDocument/didSave", "textDocument/didClose"]:
        seen.append({"method": method, "params": params})
        if method == "textDocument/didOpen":
            doc = params["textDocument"]
            notify("textDocument/publishDiagnostics", {
                "uri": doc["uri"], "version": doc["version"], "diagnostics": [{
                    "range": {"start": {"line": 0, "character": 0},
                              "end": {"line": 0, "character": 1}},
                    "severity": 2, "message": "fixture warning", "source": "fake", "code": "W1"}]})
    elif method == "workspace/didChangeConfiguration":
        seen.append({"method": method, "params": params})
    elif method == "fake/askConfiguration":
        send(id=20, method="workspace/configuration", params={"items": [{"section": "editor.option"}]})
    elif method == "fake/seen":
        reply(seen)
    elif method == "fake/pulled":
        reply(pulled)
    elif method == "fake/refreshDiagnostics":
        send(id="diagnostic-refresh", method="workspace/diagnostic/refresh")
    elif method == "fake/echo":
        reply(params)
    elif method == "fake/wait":
        waiting.add(message["id"])
    elif method == "$/cancelRequest":
        request_id = params["id"]
        if request_id == held_diagnostic:
            # An out-of-date reply racing with the client's cancellation.
            send(id=request_id, result={"kind": "full", "items": []})
            held_diagnostic = None
        else:
            assert request_id in waiting
            waiting.remove(request_id)
            send(id=request_id, error={"code": -32800, "message": "cancelled"})
            notify("fake/cancelled", None)
    elif method == "textDocument/semanticTokens/full":
        reply({"resultId": "full", "data": [0, 4, 1, 0, 1]})
    elif method == "textDocument/diagnostic":
        assert mode == "pull" and params["identifier"] == "fake"
        uri = params["textDocument"]["uri"]
        pulled.append(uri.rsplit("/", 1)[-1])
        doc = next(entry["params"]["textDocument"] for entry in reversed(seen)
                   if entry["params"]["textDocument"]["uri"] == uri)
        if uri.endswith("cancelled.ts") and pulled.count("cancelled.ts") <= 2:
            # Still loading the project: try again later.
            send(id=message["id"], error={"code": -32802, "message": "loading",
                                          "data": {"retriggerRequest": True}})
        elif uri.endswith("held.ts") and doc["version"] == 2:
            held_diagnostic = message["id"]
            notify("fake/diagnosticHeld", None)
        else:
            items = [] if doc["version"] > 1 else [{
                "range": {"start": {"line": 0, "character": 0},
                          "end": {"line": 0, "character": 1}},
                "severity": 1, "message": "pulled error"}]
            reply({"kind": "full", "items": items})
    elif method == "textDocument/semanticTokens/full/delta":
        assert params["previousResultId"] == "full"
        reply({"resultId": "delta", "edits": [{"start": 1, "deleteCount": 1, "data": [6]}]})
    elif method == "fake/crash":
        os._exit(23)
    elif method == "fake/replyThenCrash":
        reply({"value": "last reply"})
        os._exit(23)
    elif method == "shutdown":
        if mode != "hang":
            shutting_down = True
            reply(None)
    elif method == "exit":
        sys.exit(0 if shutting_down else 1)
"""#
}
