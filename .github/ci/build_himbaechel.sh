#!/bin/bash


export XRAY_DB_PATH=${DEPS_PATH}/prjxray-db
export PEPPERCORN_PATH=${DEPS_PATH}/prjpeppercorn


function get_dependencies {
    # Fetch prjxray-db
    git clone https://github.com/openXC7/prjxray-db ${XRAY_DB_PATH}
    # Fetch apycula
    pip install --break-system-packages apycula
    # Fetch prjpeppercorn, at the last revision of the database version the
    # GateMate generator accepts (gen/arch_gen.py exits on anything but its
    # EXPECTED_VERSION, 1.15)
    git clone https://github.com/YosysHQ/prjpeppercorn ${PEPPERCORN_PATH}
    git -C ${PEPPERCORN_PATH} checkout 94b7d3f8
}

function build_nextpnr {
    mkdir build
    pushd build
    cmake .. -DARCH=himbaechel -DHIMBAECHEL_UARCH="gowin;xilinx;example;gatemate;machxo2" -DHIMBAECHEL_EXAMPLE_DEVICES=example \
        -D HIMBAECHEL_XILINX_DEVICES="xc7a50t" -D HIMBAECHEL_PRJXRAY_DB=${XRAY_DB_PATH} \
        -D HIMBAECHEL_GOWIN_DEVICES="GW1N-9C;GW5A-25A" \
        -D HIMBAECHEL_PEPPERCORN_PATH=${PEPPERCORN_PATH} \
        -D HIMBAECHEL_MACHXO2_DEVICES="LCMXO2-1200;LCMXO3-6900" -D TRELLIS_INSTALL_PREFIX=${GITHUB_WORKSPACE}/.trellis -DBUILD_TESTS=on
    make nextpnr-himbaechel nextpnr-himbaechel-test -j`nproc`
    popd
}

# The unit tests this job leaves out: the ones on a die it builds no chipdb
# for (it builds the xc7a50t's).  A suite named after another die or family
# is left out whole; the rest are on an xc7k160t, an xc7k325t or an xc7a100t.
TESTS_WITHOUT_A_CHIPDB=(
    '*K325t*' '*Vx485t*' '*Kintex7*' '*Virtex7*'
    'XilinxFasmDciTest.*' 'XilinxFasmHpSlewTest.*' 'XilinxFasmHpTest.*' 'XilinxFasmTristateTest.*'
    'XilinxFasmVrefTest.an_hp_bank_gets_the_vref_of_its_standard'
    'XilinxFasmVrefTest.hstl_and_hsul_inputs_get_their_vref'
    'XilinxIoStandardTest.a_standard_a_high_performance_bank_cannot_write_is_an_error'
    'XilinxPartResourcesTest.pad_available_is_the_user_io'
    'XilinxPartResourcesTest.report_counts_a_placed_cell_on_its_bel'
)

function run_tests {
    export PATH=${GITHUB_WORKSPACE}/.yosys/bin:${PATH}
    (cd build && ./nextpnr-himbaechel-test --gtest_filter=-$(IFS=:; echo "${TESTS_WITHOUT_A_CHIPDB[*]}"))
    pushd himbaechel/uarch/xilinx/examples/arty-a35
    yosys -p "synth_xilinx -flatten -abc9 -nobram -arch xc7 -top top; write_json blinky.json" blinky.v
    ${GITHUB_WORKSPACE}/build/nextpnr-himbaechel --device xc7a35tcsg324-1 -o xdc=arty.xdc --json blinky.json -o fasm=blinky.fasm --router router2
    popd
    pushd himbaechel/uarch/xilinx/examples/sonata
    make DESIGN=johnson_sonata TOP=johnson_sonata XDC=johnson_sonata.xdc fasm
    popd
}

function run_archcheck {
    pushd build
    ./nextpnr-himbaechel --device EXAMPLE --test
    ./nextpnr-himbaechel --device LCMXO2-1200HC-4SG32C --test
    ./nextpnr-himbaechel --device LCMXO3LF-6900C-6BG256C --test
    popd
}
