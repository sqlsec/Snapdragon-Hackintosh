# 由内核和 KC 两个构建入口共同加载。每个试验使用独立的版本头、链接布局和产物。
X1E_SOURCE="$ROOT/build/xnu-x1e"
WORK="$X1E_SOURCE"
OUT_EFI="$ROOT/build/efi"
KC27_BIN="$DVM/out/kc/kc27.bin"
DARWIN_VERSION=25.5.0
case "${X1E_KC_PROFILE:-legacy}" in
  legacy) ;;
  26C60-control|26C60|26C62)
    WORK="$X1E_SOURCE/$X1E_KC_PROFILE"
    OUT_EFI="$WORK/efi"
    DARWIN_VERSION=27.3.0
    if [[ "$X1E_KC_PROFILE" == 26C60 || "$X1E_KC_PROFILE" == 26C62 ]]; then
      KC27_BIN="$ROOT/build/26C60/kc-26C60-vma2.bin"
    fi
    if [[ "$X1E_KC_PROFILE" == 26C62 ]]; then
      export X1E_ADT_GAMUT="${X1E_ADT_GAMUT:-sRGB}"
    fi
    ;;
  *) echo "Unknown X1E_KC_PROFILE: $X1E_KC_PROFILE" >&2; exit 1 ;;
esac
