"""Exercise voluntary VM handoffs between two busy Python threads."""

import sys
import threading


class Progress:
    requested = 0
    acknowledged = 0
    response = 0


def roundtrip(rounds, nested):
    progress = Progress()
    tls = threading.local()
    tls.state = "parent"
    received = []

    def respond():
        tls.state = "child"
        for turn in range(1, rounds + 1):
            while progress.requested != turn:
                pass
            received.append((turn, tls.state))
            progress.response = turn * turn
            progress.acknowledged = turn

    thread = threading.Thread(target=respond)
    thread.start()

    def request():
        answers = []
        for turn in range(1, rounds + 1):
            progress.requested = turn
            while progress.acknowledged != turn:
                pass
            answers.append(progress.response)
        return answers

    if nested:
        try:
            raise LookupError("held")
        except LookupError as exception:
            scope = {"request": request}
            exec("answers = request()", scope)
            assert sys.exception() is exception
            answers = scope["answers"]
    else:
        answers = request()

    thread.join()
    assert not thread.is_alive()
    assert tls.state == "parent"
    assert received == [(turn, "child") for turn in range(1, rounds + 1)]
    assert answers == [turn * turn for turn in range(1, rounds + 1)]


if not sys._is_gil_enabled():
    raise SystemExit(77)

# Waiting only in the VM requires the interpreter to let each thread advance.
roundtrip(24, False)
roundtrip(24, True)
