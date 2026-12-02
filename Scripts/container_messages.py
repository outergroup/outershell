"""Outer Shell's container request and response messages, for tests and tools written in Python."""
import struct

from offset_archive import offset_archive_decode, offset_archive_encode

CONTAINER_OPERATIONS = (
    "list", "checkRuntimes", "containerStorage", "cleanContainerStorage", "cleanContainerBuildCache",
    "create", "duplicate", "changeRuntime", "rename", "start", "stop", "restart", "delete",
    "mountFolder", "unmountFolder", "chooseFolder", "updateDockerfile", "updateContainerConfiguration",
    "updateResources", "rebuild", "startApp", "stopApp", "restartApp", "appLogs", "publishSocket",
    "prepareShare", "beginImport", "cancelImport", "finishImport", "supportImage", "configure",
)
API_CONTAINER_REQUEST = 35
API_CONTAINER_RESPONSE = 109


def api_message(prefix, references=()):
    """A message: its fixed prefix, then a reference (offset, length) to each value, then the values."""
    references = [value.encode("utf-8") if isinstance(value, str) else bytes(value) for value in references]
    message = bytearray(prefix)
    reference_offset = len(message)
    message.extend(bytes(8 * len(references)))
    for index, value in enumerate(references):
        struct.pack_into("<II", message, reference_offset + index * 8, len(message), len(value))
        message.extend(value)
    return bytes(message)


def api_reference(message, offset):
    start, length = struct.unpack_from("<II", message, offset)
    if start > len(message) or length > len(message) - start:
        raise RuntimeError("The message contains an invalid reference.")
    return message[start:start + length]


def container_request(operation, workspace="", arguments=None, overview=False):
    return api_message(struct.pack("<HHI", API_CONTAINER_REQUEST, CONTAINER_OPERATIONS.index(operation), 1 if overview else 0),
                       [workspace, offset_archive_encode(arguments) if arguments else b""])


def container_response_message(error=None, result=None, snapshot=None):
    return api_message(
        struct.pack("<HI", API_CONTAINER_RESPONSE, 1 if error else 0),
        [str(error) if error else "", offset_archive_encode(result) if result else b"",
         offset_archive_encode(snapshot) if snapshot else b""],
    )


def decode_container_request(message):
    """A container request's arguments, with its operation and workspace identifier."""
    if len(message) < 24 or struct.unpack_from("<H", message)[0] != API_CONTAINER_REQUEST:
        raise ValueError("The container request is invalid.")
    operation = struct.unpack_from("<H", message, 2)[0]
    workspace = api_reference(message, 8).decode("utf-8")
    encoded = api_reference(message, 16)
    request = dict(offset_archive_decode(encoded) if encoded else {})
    request["operation"] = CONTAINER_OPERATIONS[operation]
    if workspace:
        request["workspaceID"] = workspace
    return request
