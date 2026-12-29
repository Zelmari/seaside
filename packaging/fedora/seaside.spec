Name: seaside
Version: %{seaside_version}
Release: 1%{?dist}
Summary: TTY-launched Wayland compositor
License: MIT AND MPL-2.0 AND OFL-1.1 AND HPND-sell-variant AND LGPL-2.1-or-later AND LicenseRef-XFree86-1.0
URL: https://github.com/Zelmari/seaside
Source0: seaside-payload.tar

Requires: dbus-broker
Requires: foot
Requires: grim >= 1.5.0
Requires: mesa-dri-drivers
Requires: pipewire
Requires: pipewire-pulseaudio
Requires: polkit
Requires: procps-ng
Requires: rtkit
Requires: slurp
Requires: wireplumber
Requires: wl-clipboard
Requires: wofi
Requires: xdg-desktop-portal
Requires: xdg-desktop-portal-gtk
Requires: xdg-desktop-portal-wlr >= 0.8.4
Requires: xdg-utils
Requires: xorg-x11-server-Xwayland
Suggests: swayidle
Suggests: swaylock

%global debug_package %{nil}

%description
Seaside provides tiling and floating windows, workspaces, live TOML
configuration and the seasidectl command-line client.

%install
mkdir -p %{buildroot}
tar -xf %{SOURCE0} -C %{buildroot}

%files
%{_bindir}/seaside
%{_bindir}/seasidectl
%{_bindir}/seaside-clipboard
%{_bindir}/seaside-screenshot
%{_libdir}/seaside
%{_libexecdir}/seaside
%{_datadir}/seaside
%{_datadir}/icons/Seaside
%{_datadir}/xdg-desktop-portal/seaside-portals.conf
%{_datadir}/xdg-desktop-portal/portals/seaside.portal
%{_docdir}/seaside
%license %{_licensedir}/seaside
%config(noreplace) %{_sysconfdir}/xdg/xdg-desktop-portal-wlr/Seaside
