"""Boot acceptance for the provisioned DevKitC-1 connected to the test relay."""
from pytest_embedded_idf.dut import IdfDut


def test_board_boot(dut: IdfDut) -> None:
    dut.expect(r"CPU 240 MHz, flash 16777216, PSRAM 8388608")
    dut.expect(r"boot_id=[a-f0-9]{8}(-[a-f0-9]{4}){3}-[a-f0-9]{12}", timeout=60)
    dut.expect(r"Station IP \d+\.\d+\.\d+\.\d+", timeout=60)
    dut.expect("Clock synchronized by SNTP", timeout=120)
    dut.expect("Relay accepted device", timeout=60)
