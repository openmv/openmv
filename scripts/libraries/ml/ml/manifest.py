metadata(
    description="Machine Learning Extension Package.",
    version="0.0.1",
)
# Pass apps=False to leave out ml.apps.
options.defaults(apps=True)
require("ml-core", apps=options.apps)
require("ml-darknet")
require("ml-edgeimpulse")
require("ml-mediapipe")
require("ml-ultralytics")
require("ml-yolox")
