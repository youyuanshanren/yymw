# generate_docs.cmake — Doxygen documentation generation for yymw
#
# Called from root CMakeLists.txt when YYMW_BUILD_DOC=ON.
# If Doxygen is not found, this script silently returns (no error).
# Set YYMW_BUILD_DOC_PDF=ON to also generate PDF (requires LaTeX).

# ---------------------------------------------------------------------------
# Find Doxygen
# ---------------------------------------------------------------------------
find_package(Doxygen QUIET)

if(NOT DOXYGEN_FOUND)
    message(STATUS "Doxygen not found — documentation will not be built. "
                   "Install Doxygen (https://www.doxygen.nl/) and re-configure "
                   "with -DYYMW_BUILD_DOC=ON to enable.")
    return()
endif()

message(STATUS "Doxygen found: ${DOXYGEN_EXECUTABLE}")

# ---------------------------------------------------------------------------
# Locate Doxyfile
# ---------------------------------------------------------------------------
set(YYMW_DOXYFILE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/docs/doxygen")
set(YYMW_DOXYFILE "${YYMW_DOXYFILE_DIR}/Doxyfile")

if(NOT EXISTS "${YYMW_DOXYFILE}")
    message(WARNING "Doxyfile not found at ${YYMW_DOXYFILE} — skipping documentation.")
    return()
endif()

# ---------------------------------------------------------------------------
# PDF option
# ---------------------------------------------------------------------------
option(YYMW_BUILD_DOC_PDF "Also generate PDF documentation (requires LaTeX)" OFF)

if(YYMW_BUILD_DOC_PDF)
    set(YYMW_GENERATE_LATEX "YES")
    find_program(YYMW_PDFLATEX pdflatex)
    if(YYMW_PDFLATEX)
        set(YYMW_LATEX_CMD "${YYMW_PDFLATEX}")
        set(YYMW_LATEX_ARGS "-interaction=nonstopmode -halt-on-error")
    else()
        find_program(YYMW_TECTONIC tectonic)
        if(YYMW_TECTONIC)
            set(YYMW_LATEX_CMD "${YYMW_TECTONIC}")
            set(YYMW_LATEX_ARGS "")
        else()
            message(WARNING "Neither pdflatex nor tectonic found — PDF generation disabled. "
                           "Install texlive or tectonic to enable PDF output.")
            set(YYMW_GENERATE_LATEX "NO")
        endif()
    endif()
else()
    set(YYMW_GENERATE_LATEX "NO")
endif()

# ---------------------------------------------------------------------------
# Configure Doxyfile (substitute @VAR@ placeholders)
# ---------------------------------------------------------------------------
set(YYMW_DOXYFILE_OUT "${CMAKE_CURRENT_BINARY_DIR}/Doxyfile.configured")

file(READ "${YYMW_DOXYFILE}" YYMW_DOXYFILE_CONTENT)

string(REPLACE "@PROJECT_VERSION@" "${PROJECT_VERSION}"
       YYMW_DOXYFILE_CONTENT "${YYMW_DOXYFILE_CONTENT}")
string(REPLACE "@yymw_SOURCE_DIR@" "${yymw_SOURCE_DIR}"
       YYMW_DOXYFILE_CONTENT "${YYMW_DOXYFILE_CONTENT}")
string(REPLACE "@CMAKE_CURRENT_BINARY_DIR@" "${CMAKE_CURRENT_BINARY_DIR}"
       YYMW_DOXYFILE_CONTENT "${YYMW_DOXYFILE_CONTENT}")
string(REPLACE "@GENERATE_LATEX@" "${YYMW_GENERATE_LATEX}"
       YYMW_DOXYFILE_CONTENT "${YYMW_DOXYFILE_CONTENT}")

file(WRITE "${YYMW_DOXYFILE_OUT}" "${YYMW_DOXYFILE_CONTENT}")

# ---------------------------------------------------------------------------
# Custom target: docs
# ---------------------------------------------------------------------------
set(YYMW_DOC_OUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/doxygen/html")

add_custom_target(
    docs
    COMMAND ${DOXYGEN_EXECUTABLE} "${YYMW_DOXYFILE_OUT}"
    WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
    COMMENT "Generating Doxygen documentation (output: ${YYMW_DOC_OUT_DIR})"
    VERBATIM
)

# ---------------------------------------------------------------------------
# PDF compilation (POST_BUILD)
# ---------------------------------------------------------------------------
if(YYMW_GENERATE_LATEX STREQUAL "YES")
    set(YYMW_LATEX_DIR "${CMAKE_CURRENT_BINARY_DIR}/doxygen/latex")
    set(YYMW_PDF_OUT "${YYMW_LATEX_DIR}/refman.pdf")

    add_custom_command(
        TARGET docs POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E echo "Compiling PDF documentation..."
        COMMAND ${YYMW_LATEX_CMD} ${YYMW_LATEX_ARGS} refman.tex
        WORKING_DIRECTORY "${YYMW_LATEX_DIR}"
        COMMENT "Compiling PDF (output: ${YYMW_PDF_OUT})"
        VERBATIM
    )
endif()

# Install docs (optional — only if DESTDIR or CMAKE_INSTALL_PREFIX is set)
install(
    DIRECTORY "${YYMW_DOC_OUT_DIR}/"
    DESTINATION "${CMAKE_INSTALL_DOCDIR}/doxygen/html"
    OPTIONAL
    COMPONENT documentation
)
