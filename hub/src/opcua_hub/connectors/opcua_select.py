"""Batched recursive browse of an OPC UA address space (bridge selector, design D2).

``select`` walks the hierarchy below each root depth-first with batched
``Browse``/``BrowseNext`` calls, then reads the attributes bridges need
(DataType, ValueRank, AccessLevel, Description, EngineeringUnits, EURange) in
batched ``Read`` calls. Properties (``HasProperty``) are not items: they are
read as metadata of their variable.
"""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import TYPE_CHECKING, Any

from asyncua import ua

from ..bridges.naming import selected

if TYPE_CHECKING:
    from .opcua import OpcUaConnector

#: Variant type -> tag datatype (inverse of the local projection's table).
VARIANT_TO_TAG: dict[ua.VariantType, str] = {
    ua.VariantType.Boolean: "bool",
    ua.VariantType.SByte: "int8",
    ua.VariantType.Int16: "int16",
    ua.VariantType.Int32: "int32",
    ua.VariantType.Int64: "int64",
    ua.VariantType.Byte: "uint8",
    ua.VariantType.UInt16: "uint16",
    ua.VariantType.UInt32: "uint32",
    ua.VariantType.UInt64: "uint64",
    ua.VariantType.Float: "float",
    ua.VariantType.Double: "double",
    ua.VariantType.String: "string",
    ua.VariantType.DateTime: "datetime",
    ua.VariantType.Guid: "guid",
    ua.VariantType.ByteString: "bytes",
    ua.VariantType.LocalizedText: "string",
    ua.VariantType.QualifiedName: "string",
    ua.VariantType.NodeId: "string",
    ua.VariantType.StatusCode: "uint32",
}

_MASK = ua.NodeClass.Object.value | ua.NodeClass.Variable.value | ua.NodeClass.Method.value


@dataclass
class SelectedNode:
    root: str  # root address as configured
    root_name: str  # BrowseName of the root
    rel_path: list[str]  # BrowseNames below the root
    address: str  # stable (nsu=) address
    node_class: str  # "Variable" | "Method"
    parent: str | None = None  # address of the parent (objects of methods)
    datatype: str | None = None  # tag datatype (variables)
    ua_datatype: str | None = None
    value_rank: int = -1
    access: list[str] = field(default_factory=list)
    description: str | None = None
    unit: str | None = None
    eu_range: dict[str, float] | None = None

    @property
    def path(self) -> list[str]:
        return [self.root_name, *self.rel_path]

    @property
    def rel(self) -> str:
        return "/".join(self.rel_path)

    def meta(self) -> dict[str, Any]:
        out: dict[str, Any] = {"node_id": self.address, "datatype": self.ua_datatype, "access": self.access}
        if self.unit:
            out["unit"] = self.unit
        if self.description:
            out["description"] = self.description
        if self.eu_range:
            out["eu_range"] = self.eu_range
        if self.value_rank >= 0:
            out["value_rank"] = self.value_rank
        return out


@dataclass
class _Pending:
    nid: ua.NodeId
    rel: list[str]
    depth: int
    node: SelectedNode | None  # set for selected variables (to attach properties)
    props_only: bool = False  # at max depth: only look for the variable's properties


def _desc(nid: ua.NodeId) -> ua.BrowseDescription:
    d = ua.BrowseDescription()
    d.NodeId = nid
    d.BrowseDirection = ua.BrowseDirection.Forward
    d.ReferenceTypeId = ua.NodeId(ua.ObjectIds.HierarchicalReferences)
    d.IncludeSubtypes = True
    d.NodeClassMask = _MASK
    d.ResultMask = ua.BrowseResultMask.All
    return d


async def _browse_batch(conn: OpcUaConnector, nids: list[ua.NodeId], per_node: int) -> list[list[ua.ReferenceDescription]]:
    c = conn._client()
    params = ua.BrowseParameters()
    params.View = ua.ViewDescription()
    params.RequestedMaxReferencesPerNode = per_node
    params.NodesToBrowse = [_desc(n) for n in nids]
    results = await c.uaclient.browse(params)
    out: list[list[ua.ReferenceDescription]] = []
    for res in results:
        refs = list(res.References or [])
        cp = res.ContinuationPoint
        while cp:
            nparams = ua.BrowseNextParameters()
            nparams.ReleaseContinuationPoints = False
            nparams.ContinuationPoints = [cp]
            (more,) = await c.uaclient.browse_next(nparams)
            refs.extend(more.References or [])
            cp = more.ContinuationPoint
        out.append(refs)
    return out


async def _read(conn: OpcUaConnector, reqs: list[tuple[ua.NodeId, int]]) -> list[ua.DataValue]:
    c = conn._client()
    out: list[ua.DataValue] = []
    for i in range(0, len(reqs), 500):
        params = ua.ReadParameters()
        for nid, attr in reqs[i:i + 500]:
            rv = ua.ReadValueId()
            rv.NodeId = nid
            rv.AttributeId = attr
            params.NodesToRead.append(rv)
        out.extend(await c.uaclient.read(params))
    return out


def _val(dv: ua.DataValue) -> Any:
    if dv is None or dv.StatusCode is not None and not dv.StatusCode.is_good():
        return None
    return dv.Value.Value if dv.Value is not None else None


async def select(conn: OpcUaConnector, roots: list[str], *, max_depth: int = 10,
                 include: list[str] | None = None, exclude: list[str] | None = None,
                 per_node: int = 1000, methods: bool = False) -> list[SelectedNode]:
    """Variables (and with ``methods`` also Methods) below ``roots``, filtered on the relative path."""
    out: list[SelectedNode] = []
    props: list[tuple[SelectedNode, str, ua.NodeId]] = []
    for root in roots:
        root_nid = conn.node_id(root)
        (bn,) = await _read(conn, [(root_nid, ua.AttributeIds.BrowseName)])
        qn = _val(bn)
        if qn is None:
            raise ua.UaStatusCodeError(bn.StatusCode.value if bn.StatusCode else ua.StatusCodes.BadNodeIdUnknown)
        root_name = qn.Name
        visited = {root_nid.to_string()}
        frontier = [_Pending(root_nid, [], 0, None)]
        while frontier:
            batch, frontier = frontier[:100], frontier[100:]
            results = await _browse_batch(conn, [p.nid for p in batch], per_node)
            nxt: list[_Pending] = []
            for parent, refs in zip(batch, results, strict=True):
                for r in refs:
                    nid = r.NodeId
                    ref_type = r.ReferenceTypeId
                    is_prop = ref_type.NamespaceIndex == 0 and ref_type.Identifier == ua.ObjectIds.HasProperty
                    name = r.BrowseName.Name
                    if is_prop:
                        if parent.node is not None and name in ("EngineeringUnits", "EURange"):
                            props.append((parent.node, name, nid))
                        continue
                    if parent.props_only:
                        continue
                    key = nid.to_string()
                    if key in visited:
                        continue
                    visited.add(key)
                    nc = r.NodeClass.value if hasattr(r.NodeClass, "value") else int(r.NodeClass)
                    rel = [*parent.rel, name]
                    node: SelectedNode | None = None
                    if nc in (ua.NodeClass.Variable.value, ua.NodeClass.Method.value):
                        kind = "Variable" if nc == ua.NodeClass.Variable.value else "Method"
                        if (kind == "Variable" or methods) and selected("/".join(rel), include, exclude):
                            node = SelectedNode(root, root_name, rel, conn.stable_address(nid), kind,
                                                parent=conn.stable_address(parent.nid))
                            out.append(node)
                    if nc == ua.NodeClass.Method.value:
                        continue
                    depth = parent.depth + 1
                    if depth < max_depth:
                        nxt.append(_Pending(nid, rel, depth, node))
                    elif node is not None:
                        nxt.append(_Pending(nid, rel, depth, node, props_only=True))
            frontier.extend(nxt)
    await _attributes(conn, out, props)
    return out


async def _attributes(conn: OpcUaConnector, nodes: list[SelectedNode],
                      props: list[tuple[SelectedNode, str, ua.NodeId]]) -> None:
    variables = [n for n in nodes if n.node_class == "Variable"]
    attrs = (ua.AttributeIds.DataType, ua.AttributeIds.ValueRank, ua.AttributeIds.UserAccessLevel,
             ua.AttributeIds.Description)
    reqs = [(conn.node_id(n.address), a) for n in variables for a in attrs]
    reqs += [(conn.node_id(n.address), ua.AttributeIds.Description) for n in nodes if n.node_class == "Method"]
    values = await _read(conn, reqs)
    it = iter(values)
    for n in variables:
        dt, rank, access, desc = (_val(next(it)) for _ in attrs)
        n.value_rank = int(rank) if rank is not None else -1
        if isinstance(dt, ua.NodeId):
            n.ua_datatype = conn._type_name(dt)
            vt = await conn._datatype_variant(dt)
            base = VARIANT_TO_TAG.get(vt) if vt is not None else None
            n.datatype = (base or "json") + ("[]" if n.value_rank >= 1 and base else "")
        mask = int(access or 0)
        n.access = [a for a, bit in (("read", 1), ("write", 2), ("history", 4)) if mask & bit]
        if desc is not None and getattr(desc, "Text", None):
            n.description = desc.Text
    for n in nodes:
        if n.node_class == "Method":
            desc = _val(next(it))
            if desc is not None and getattr(desc, "Text", None):
                n.description = desc.Text
    if props:
        pvals = await _read(conn, [(nid, ua.AttributeIds.Value) for _, _, nid in props])
        for (n, name, _), dv in zip(props, pvals, strict=True):
            v = _val(dv)
            if v is None:
                continue
            if name == "EngineeringUnits":
                text = getattr(getattr(v, "DisplayName", None), "Text", None)
                n.unit = text or None
            elif name == "EURange":
                n.eu_range = {"low": float(v.Low), "high": float(v.High)}
