from cryptography import x509

from opcua_hub.certs import generate


def test_generate_and_keep(tmp_path):
    assert generate("urn:opcua-server:hub", tmp_path) is True
    cert = x509.load_der_x509_certificate((tmp_path / "server.der").read_bytes())
    san = cert.extensions.get_extension_for_class(x509.SubjectAlternativeName).value
    assert "urn:opcua-server:hub" in san.get_values_for_type(x509.UniformResourceIdentifier)
    assert (tmp_path / "server.key.pem").stat().st_mode & 0o077 == 0
    before = (tmp_path / "server.der").read_bytes()
    assert generate("urn:opcua-server:hub", tmp_path) is False
    assert (tmp_path / "server.der").read_bytes() == before
