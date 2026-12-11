from cstest.flightpath import Flight, frame_times


def test_locate_and_walk_follow_the_path():
    # Two legs that cross back over the first: the walk keeps to the leg the flight is on.
    flight = Flight((0.0, 0.0), [(10000.0, 0.0), (5000.0, 0.0)], 2500.0)
    assert flight.seconds == 6.0
    distance, leg, off = flight.locate(2500.0, 100.0)
    assert (round(distance), leg, round(off)) == (2500, 0, 100)
    prints = [(i, 0, 0, x, 0.0) for i, x in enumerate([2000.0, 6000.0, 9900.0, 9000.0, 6000.0])]
    times = frame_times(flight, prints)
    assert [round(times[i][0], 2) for i in range(5)] == [0.8, 2.4, 3.96, 4.4, 5.6]
    assert times[4][1] == 1
