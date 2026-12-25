# MagickGUI
My GUI for Magick
# Compile
sudo apt install build-essential libgtk-3-dev imagemagick

gcc -O2 -Wall -Wextra magick_gui.c -o magick-gui $(pkg-config --cflags --libs gtk+-3.0)
# Run
./magick-gui
