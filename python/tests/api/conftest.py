from __future__ import annotations

from typing import Any, Optional

import pytest
from fastapi.testclient import TestClient

from opcua_server.api.app import create_app
from opcua_server.api.deps import get_gateway
from opcua_server.api.models import (
    BrowseResult,
    HistoryResult,
    HistorySample,
    MethodArg,
    NodeSummary,
    NodeValue,
)
from opcua_server.api.settings import ApiSettings


class FakeGateway:
    """In-memory stand-in for OpcuaGateway used in router tests."""

    def __init__(self) -> None:
        self.connected = True
        self.values = {"ns=1;i=2001": 0.0}
        self.writes: list[tuple] = []
        self.calls: list[tuple] = []

    async def browse(self, root: Optional[str]) -> BrowseResult:
        return BrowseResult(
            root=root or "i=85",
            nodes=[
                NodeSummary(
                    node_id="ns=2;s=Sine",
                    browse_name="2:Sine",
                    display_name="Sine",
                    node_class="Variable",
                    data_type="Double",
                    access_level=["CurrentRead", "HistoryRead"],
                )
            ],
        )

    async def read(self, node_id: str) -> NodeValue:
        return NodeValue(
            node_id=node_id,
            value=self.values.get(node_id, 1.23),
            data_type="Double",
            status_code="Good",
        )

    async def write(self, node_id: str, value: Any, data_type: Optional[str]) -> NodeValue:
        self.writes.append((node_id, value, data_type))
        self.values[node_id] = value
        return await self.read(node_id)

    async def call_method(self, node_id: str, method: str, args: list[MethodArg]) -> list[Any]:
        self.calls.append((node_id, method, [a.value for a in args]))
        return [sum(a.value for a in args)]

    async def history_read(self, node_id, start, end, limit) -> HistoryResult:
        return HistoryResult(
            node_id=node_id,
            samples=[HistorySample(value=1.0), HistorySample(value=2.0)],
        )


@pytest.fixture
def fake_gateway() -> FakeGateway:
    return FakeGateway()


def _build(settings: ApiSettings, gateway: FakeGateway) -> TestClient:
    app = create_app(settings)
    app.state.gateway = gateway
    app.dependency_overrides[get_gateway] = lambda: gateway
    # Construct without the lifespan context so the real gateway never connects.
    return TestClient(app)


@pytest.fixture
def client(fake_gateway: FakeGateway) -> TestClient:
    return _build(ApiSettings(api_keys=""), fake_gateway)


@pytest.fixture
def secured_client(fake_gateway: FakeGateway) -> TestClient:
    return _build(ApiSettings(api_keys="secret"), fake_gateway)
