"""A shelf of books."""


class Shelf:
    def __init__(self):
        self.books = []

    def add(self, title):
        self.books.append(title)
