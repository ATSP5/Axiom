"""Przykład do konwersji."""
import math

class Punkt(object):
    def __init__(self, x, y=0):
        self.x = x
        self.y = y

    def dlugosc(self) -> float:
        return math.sqrt(self.x ** 2 + self.y ** 2)

def opis(p):
    if p.dlugosc() > 1: return "daleko"
    elif p.x == 0:
        return None
    else:
        return f"blisko {p.x}"

maska = 6 ^ 3
kw = lambda v: v * v
print(Punkt(3, 4).dlugosc(), opis(Punkt(0, 0.5)), maska, kw(3), {}, True)
