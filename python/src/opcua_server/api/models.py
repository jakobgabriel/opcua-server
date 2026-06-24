from __future__ import annotations

from typing import Any, Optional

from pydantic import BaseModel, Field

# --- Address space ---

class NodeSummary(BaseModel):
    node_id: str
    browse_name: str
    display_name: str
    node_class: str
    data_type: Optional[str] = None
    access_level: list[str] = Field(default_factory=list)


class BrowseResult(BaseModel):
    root: str
    nodes: list[NodeSummary]


class NodeValue(BaseModel):
    node_id: str
    value: Any
    data_type: Optional[str] = None
    status_code: str = "Good"
    source_timestamp: Optional[str] = None


class WriteRequest(BaseModel):
    value: Any
    # OPC UA VariantType name, e.g. "Double". Inferred from the node when omitted.
    data_type: Optional[str] = None


class MethodArg(BaseModel):
    value: Any
    data_type: Optional[str] = None


class MethodCallRequest(BaseModel):
    method: str = Field(..., description="NodeId of the method to invoke")
    args: list[MethodArg] = Field(default_factory=list)


class MethodCallResponse(BaseModel):
    outputs: list[Any]


class HistorySample(BaseModel):
    value: Any
    status_code: str = "Good"
    source_timestamp: Optional[str] = None


class HistoryResult(BaseModel):
    node_id: str
    samples: list[HistorySample]


# --- Admin / config ---

class ConfigRenderRequest(BaseModel):
    profile: str = "default"
    port: Optional[int] = None
    security: Optional[list[str]] = None
    users: Optional[list[str]] = None
    simulators: Optional[list[str]] = None
    nodesets: Optional[list[str]] = None
    log_level: Optional[str] = None


class ValidateResult(BaseModel):
    errors: list[str]


# --- Admin / lifecycle ---

class ServerUpRequest(ConfigRenderRequest):
    image: str = "opcua-server:latest"
    name: str = "opcua-server"
    detach: bool = True
    compose: bool = False


class ServerDownRequest(BaseModel):
    name: str = "opcua-server"
    compose: bool = False
    profile: str = "default"


class LifecycleResponse(BaseModel):
    name: str
    status: str
    endpoint: Optional[str] = None


class HealthResponse(BaseModel):
    name: str
    docker_health: str
    opcua_connected: bool
