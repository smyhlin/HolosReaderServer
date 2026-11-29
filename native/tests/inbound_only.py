"""Install Linux seccomp in the child before exec. The HTTP client stays outside."""
import ctypes as c
import errno
import socket

def restrict_server():
    sec = c.CDLL("libseccomp.so.2")
    sec.seccomp_init.argtypes = [c.c_uint32]
    sec.seccomp_init.restype = c.c_void_p
    sec.seccomp_syscall_resolve_name.argtypes = [c.c_char_p]
    class Compare(c.Structure):
        _fields_ = [("arg", c.c_uint), ("op", c.c_uint),
                    ("datum_a", c.c_uint64), ("datum_b", c.c_uint64)]
    sec.seccomp_rule_add_array.argtypes = [c.c_void_p,c.c_uint32,c.c_int,c.c_uint,c.POINTER(Compare)]
    sec.seccomp_load.argtypes = [c.c_void_p]
    sec.seccomp_release.argtypes = [c.c_void_p]
    ctx = sec.seccomp_init(0x7fff0000)  # SCMP_ACT_ALLOW
    if not ctx:
        raise RuntimeError("seccomp init")
    def deny(name, condition=None):
        nr=sec.seccomp_syscall_resolve_name(name.encode())
        if nr < 0:
            raise RuntimeError("unknown syscall: " + name)
        result=sec.seccomp_rule_add_array(ctx,0x50000 | errno.EPERM,nr,
            int(condition is not None),c.byref(condition) if condition is not None else None)
        if result: raise RuntimeError("seccomp rule: " + name)
    for name in ("connect","sendmsg","sendmmsg","io_uring_setup"):
        deny(name)
    # Permit send() on accepted sockets. Deny sendto() with a destination,
    # including connectionless datagrams and TCP Fast Open destinations.
    deny("sendto", Compare(4,1,0,0))  # SCMP_CMP_NE
    if sec.seccomp_load(ctx): raise RuntimeError("seccomp load")
    sec.seccomp_release(ctx)
    # Verify actual kernel enforcement before the model is loaded.
    with socket.socket() as probe:
        if probe.connect_ex(("127.0.0.1",1)) != errno.EPERM:
            raise RuntimeError("outbound connect restriction missing")
    with socket.socket(type=socket.SOCK_DGRAM) as probe:
        try: probe.sendto(b"",("127.0.0.1",1))
        except PermissionError: pass
        else: raise RuntimeError("datagram restriction missing")
