"""What the generator cannot work out for this game by itself."""

# jump tables whose shape the generator does not recognise: {address of the jr: (table, entries)}
TABLES = {
    0x80060134: (0x80047964, 8),        # the check of the range is in another branch
}

# functions nothing in the data or the code points at in a way the generator sees
ENTRIES = []

# words that look like pointers to code and are not
NOT_ENTRIES = set()
