# ──────────────────────────────────────────────────────────────────────────
# Dependencies.cmake — Camshaft's pinned dependencies.
#
# Included after project() by the root CMakeLists.txt. Resolution (sibling
# clone or pinned commit) is FxmeDeps.cmake's.
#
# Camshaft uses FxmeFX as a source library (effect DSP and components,
# CommonAssets.cmake, FxmeModulePresets.cmake) and never runs FxmeFX's own
# CMakeLists, so it pins JUCE and FxmeTools itself, before FxmeFX. FxmeTools
# is pinned to the commit the FxmeFX pin was validated with.
# ──────────────────────────────────────────────────────────────────────────

include_guard(GLOBAL)
include(${CMAKE_CURRENT_LIST_DIR}/FxmeDeps.cmake)

fxme_dependency(JUCE https://github.com/juce-framework/JUCE 9.0.4 SHALLOW)
fxme_dependency(FxmeTools https://github.com/odoare/FxmeTools
    3fc3820d066d722a989e059f82c45b9bd9bab2ee)
fxme_dependency(FxmeFX https://github.com/odoare/FxmeFX
    8d30023a09c46b0d0e5754b9450e39a1d1cd576b)
# CLAP format (fxmetools_add_clap). Its last tag predates JUCE 9 support:
# pinned to a commit. Brings the clap and clap-helpers submodules along.
fxme_dependency(ClapJuceExtensions https://github.com/free-audio/clap-juce-extensions
    7adee3a1bd4684d4caa5601100e364abccff4b4d
    SIBLING clap-juce-extensions)

add_subdirectory(${JUCE_DIR} JUCE)

# Registers the `FxmeTools` JUCE module, FxmeCore, fxmetools_attach() and
# fxmetools_add_clap().
include(${FXMETOOLS_DIR}/cmake/FxmeTools.cmake)
