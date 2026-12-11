"""Request bodies of the management API (they also drive the OpenAPI document)."""

from __future__ import annotations

from typing import Any, Literal

from pydantic import BaseModel, ConfigDict, Field

Quality = Literal["good", "uncertain", "bad"]


class EURange(BaseModel):
    """Engineering range of a value (the OPC UA EURange property)."""

    model_config = ConfigDict(extra="forbid")
    low: float
    high: float


class TagIn(BaseModel):
    model_config = ConfigDict(extra="forbid")
    name: str = Field(description="Path-like name: segments of [A-Za-z0-9_-] joined by '/'", examples=["Line1/Speed"])
    datatype: str = Field(description="bool, int8..int64, uint8..uint64, float, double, string, datetime, guid, "
                                      "bytes, json, or an array '<type>[]'", examples=["double"])
    access: Literal["read", "readwrite"] = "readwrite"
    unit: str | None = None
    description: str | None = None
    display_path: list[str] | None = Field(None, description="Original names per segment for OPC UA display")
    eu_range: EURange | None = None
    value: Any = Field(None, description="Optional initial value")


class TagUpdate(BaseModel):
    model_config = ConfigDict(extra="forbid")
    datatype: str
    access: Literal["read", "readwrite"] = "readwrite"
    unit: str | None = None
    description: str | None = None
    display_path: list[str] | None = None
    eu_range: EURange | None = None


class ValueIn(BaseModel):
    model_config = ConfigDict(extra="forbid")
    value: Any
    quality: Quality = "good"
    source_ts: str | None = Field(None, description="RFC 3339; defaults to the time of receipt")


class BatchWrite(ValueIn):
    name: str


class BatchIn(BaseModel):
    model_config = ConfigDict(extra="forbid")
    reads: list[str] = Field(default_factory=list)
    writes: list[BatchWrite] = Field(default_factory=list)


class ConnectorIn(BaseModel):
    model_config = ConfigDict(extra="forbid")
    id: str = Field(examples=["broker1"])
    kind: str = Field(examples=["mqtt"])
    enabled: bool = True
    description: str | None = None
    config: dict[str, Any] = Field(default_factory=dict,
                                   description="Validated against the kind's config_schema (GET /connector-kinds/{kind})")


class ConnectorReplace(BaseModel):
    model_config = ConfigDict(extra="forbid")
    kind: str | None = None
    enabled: bool = True
    description: str | None = None
    config: dict[str, Any] = Field(default_factory=dict)


class ConnectorPatch(BaseModel):
    model_config = ConfigDict(extra="forbid")
    enabled: bool | None = None
    description: str | None = None
    config: dict[str, Any] | None = Field(None, description="Merged into the current config (top-level keys)")


class ReadIn(BaseModel):
    model_config = ConfigDict(extra="forbid")
    addresses: list[str] = Field(min_length=1, max_length=1000)


class WriteIn(ValueIn):
    address: str
    options: dict[str, Any] = Field(default_factory=dict)


class CallIn(BaseModel):
    model_config = ConfigDict(extra="forbid")
    method: str = Field(examples=["nsu=urn:opcua-server:demo;s=Add"])
    object: str | None = Field(None, description="Object the method is called on; default: its parent")
    args: list[Any] | dict[str, Any] = Field(default_factory=list,
                                             description="By position, or by argument name",
                                             examples=[{"a": 2, "b": 3.5}])
    timeout_ms: int | None = Field(None, ge=100, le=600000)


class RouteIn(BaseModel):
    """A route. Keys not listed here (``qos``, ``retain``, ``format``, ``body``...) go to the connector."""

    model_config = ConfigDict(extra="allow")
    id: str = Field(examples=["speed-in"])
    source: str = Field(examples=["broker1:plant/line1/speed"])
    target: str = Field(examples=["tag:Line1/Speed"])
    enabled: bool = True
    description: str | None = None
    mode: Literal["subscribe", "poll"] | None = None
    poll_interval_ms: int = 1000
    create_tag: bool = True
    tag_template: str | None = None
    extract: str | None = Field(None, description="JSON pointer into object values")
    scale: dict[str, float] | None = Field(None, description="{factor, offset}")
    deadband: dict[str, float] | None = Field(None, description="{absolute: n} or {percent: n}")
    min_interval_ms: int | None = None


def route_spec(body: BaseModel) -> dict[str, Any]:
    return {k: v for k, v in body.model_dump().items() if v is not None}
