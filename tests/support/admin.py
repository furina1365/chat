import hashlib
from tests.support import registration as REGISTRATION


PASSWORD = "isolated administrator regression password"


def password_hash():
    salt = "57d63be80ddc4338a34c94b005ef0871"
    digest = hashlib.scrypt(PASSWORD.encode(), salt=salt.encode(), n=32768, r=8, p=3,
                            maxmem=64 * 1024 * 1024, dklen=32).hex()
    return f"scrypt$32768$8$3${salt}${digest}"


def configuration(databases, enabled=True):
    config = REGISTRATION.enabled_config(databases)
    config["auth"]["turnstile"]["enabled"] = enabled
    config["auth"]["admin_password_hash"] = password_hash()
    config["auth"]["login_attempts"] = 30
    return config


def admin_login(client, status=200, token=None, password=PASSWORD, code=None):
    body = {"password": password}
    if token is not None:
        body["turnstile_token"] = token
    data, cookie = client.api("/api/admin/login", status, body)
    if code:
        assert data["code"] == code and cookie is None, (data, cookie)
        return None
    assert data == {"ok": True} and cookie and "HttpOnly; SameSite=Lax; Max-Age=3600" in cookie, (data, cookie)
    return cookie.split(";", 1)[0]
