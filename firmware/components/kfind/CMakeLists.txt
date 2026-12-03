# Find Hub beacon maths, from github.com/Rein033/kode-findhub (components/kfind).
idf_component_register(
    SRCS "src/kfind.c" "src/kfind_crypto.c" "uecc/uECC.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "uecc"
)
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    uECC_SUPPORTS_secp192r1=0 uECC_SUPPORTS_secp224r1=0 uECC_SUPPORTS_secp256r1=0
    uECC_SUPPORTS_secp256k1=0 uECC_SUPPORT_COMPRESSED_POINT=0 uECC_PLATFORM=uECC_arch_other)
