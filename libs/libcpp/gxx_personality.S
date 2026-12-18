# __gxx_personality_v0 for objects built outside the SDK libs.
#
# scripts/CoffSectionSplit.cs renames libc++abi's personality routine to
# __rxdk_gxx_personality_v0 in the SDK libs, and every library reference to it.
# lld keeps a defined __gxx_personality_v0 whatever refers to it, and with it
# __cxa_begin_catch, std::terminate and libunwind, so under the standard name
# every title that loads a libc++abi object with a catch linked the exception
# runtime. Under the libs' name the routine is kept only through the split
# .eh_frame of the live library functions that have landing pads.
#
# A title's own objects built with exceptions still name __gxx_personality_v0,
# and lld does not follow their (unsplit) .eh_frame. Their reference pulls in
# this object, which makes the name an alias of the routine and keeps it.
	.section .drectve,"yni"
	.ascii " -include:___rxdk_gxx_personality_v0"
	.weak ___gxx_personality_v0
	.set ___gxx_personality_v0, ___rxdk_gxx_personality_v0
