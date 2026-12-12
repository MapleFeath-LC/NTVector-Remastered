// Android/Termux libc++abi 兼容桩
//

#if defined(__ANDROID__)

extern "C" {

__attribute__((weak))
void __cxa_init_primary_exception(void*, void*, void (*)(void*)) {
}

// std::exception_ptr::__from_native_exception_pointer(void*)
// Mangled name queried via: nm -u libdatachannel-static.a | grep from_native
__attribute__((weak))
void _ZNSt13exception_ptr31__from_native_exception_pointerEPv(void*) {
}

}

#endif
