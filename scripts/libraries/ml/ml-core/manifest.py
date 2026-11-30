metadata(version="0.0.1")
# The apps need audio or the ML ops, boards with neither leave them out.
options.defaults(apps=True)
if options.apps:
    package("ml")
else:
    package("ml", files=["__init__.py", "model.py", "preprocessing.py", "utils.py"])
