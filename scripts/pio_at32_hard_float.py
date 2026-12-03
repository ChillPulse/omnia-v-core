Import("env")
# The ArteryTek at32firmlib platform sets -mcpu/-mthumb in LINKFLAGS but never
# appends -mfloat-abi/-mfpu, and PlatformIO build_flags reach the compiler only.
# Result: hard-float objects are linked against a soft-float target and ld dies
# with "uses VFP register arguments, ... does not". Append the flags explicitly.
env.Append(LINKFLAGS=["-mfloat-abi=hard", "-mfpu=fpv4-sp-d16"])
