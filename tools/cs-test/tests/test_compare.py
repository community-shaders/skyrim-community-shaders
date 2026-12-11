import compare

OLD = "epochMs,frame,label,localMiB,budgetMiB,nonLocalMiB,privateMiB,workingSetMiB\n"
NEW = OLD.rstrip("\n") + ",peakWorkingSetMiB\n"


def write(folder, header, rows):
    folder.mkdir()
    (folder / "CS-AB-memory.csv").write_text(header + "".join(rows), encoding="utf-8")
    return str(folder)


def test_marks_and_peaks_show_working_set(tmp_path, capsys):
    run = write(tmp_path / "new", NEW, ["1,1,,100,200,30,9000,5000,5100\n", "2,2,fly-end @1/2 exterior,110,200,31,9500,5200,6000\n"])
    compare.main([run])
    out = capsys.readouterr().out
    assert "-- Working set (MiB)" in out
    assert "5200" in out.split("-- Working set (MiB)")[1].splitlines()[1]
    # The kernel's peak (6000) is above every row's working set.
    assert out.rstrip().splitlines()[-1].split()[-1] == "6000"


def test_reads_a_probe_file_without_peak_working_set(tmp_path, capsys):
    run = write(tmp_path / "old", OLD, ["1,1,,100,200,30,9000,5000\n", "2,2,held-15,110,200,31,9500,5200\n"])
    rows = compare.read_rows(run)
    assert rows[0]["peakWorkingSetMiB"] is None and rows[1]["workingSetMiB"] == 5200
    compare.main(["--peaks", run])
    assert capsys.readouterr().out.rstrip().splitlines()[-1].split()[-1] == "5200"
