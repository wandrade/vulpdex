# Set up Spotify from scratch

This guide takes you from no Spotify developer app to a working Vulpdex connection. You do the dashboard work once. Each person who uses the box still needs their own Spotify account added in step 6. Keep the Vulpdex device and the phone or computer you are setting it up with on the same Wi-Fi network.

## 1. Before you start

You need a Spotify account. If you do not have one, create it at [spotify.com/signup](https://www.spotify.com/signup) and come back when it is ready.

Playback control needs Spotify Premium on the account that will control playback. A Free account can sign in and read playlists, but it cannot start, pause, skip, change volume or transfer playback. The Vulpdex app itself is free and open source. Spotify also requires the account that owns the developer app to have an active Premium subscription while the app is in development mode, so use a Premium account to create the app.

A development-mode app can hold up to 5 authenticated Spotify users, including the owner. That is enough for a household or a small room. The dashboard may show its own counter, but 5 is the current limit. More than that requires Extended Quota Mode, which Spotify reserves for established commercial services.

## 2. Open the Spotify Developer Dashboard

1. In a browser, open [developer.spotify.com/dashboard](https://developer.spotify.com/dashboard).
2. Log in with your Spotify account. If you do not have one, create it first, then return to this address.
3. If Spotify asks you to accept the Developer Terms, read them and accept. The dashboard will not let you create an app until you do.

## 3. Create the app

Click `Create app`. Fill in the form like this:

1. `App name`: enter `Vulpdex`.
2. `App description`: enter `Controls Spotify playback from a Vulpdex cartridge jukebox.`
3. `Website`: enter `https://github.com/wandrade/vulpdex`.
4. `Redirect URI`: paste exactly `https://wandrade.github.io/vulpdex/spotify-callback.html`, then click the `Add` button next to the field. The address must appear as a separate entry before you save.

The Redirect URI must match character for character. Use `https`, not `http`. Use the lower-case path exactly as written. Do not add a trailing slash. Do not add `www`. A single different character will break the login later.

If you need to fix the address later, open the app, click `Settings`, find `Redirect URIs`, paste the address, click `Add`, then click `Save`.

Under `Which API/SDKs are you planning to use?`, tick `Web API`. Leave the other options unticked. If a Developer Terms checkbox appears on this form, tick it.

Click `Save` or `Create` to finish. Spotify opens the new app's overview page.

Before you go further, confirm that the bounce page is live. Open [wandrade.github.io/vulpdex/spotify-callback.html](https://wandrade.github.io/vulpdex/spotify-callback.html) in a browser. It should say that the Spotify authorization code or state is missing. That message is correct when you open the page directly. A 404 means the GitHub Pages site is not published, and login cannot work until it is.

## 4. Copy the Client ID and Client secret

1. On the app's overview page, click `Settings`.
2. Find `Client ID` under Basic Information. Click the copy button, or select the whole value and copy it.
3. Find `Client secret`. It is hidden at first. Click `View client secret`, then copy the full value.
4. Keep both values handy for the next step. Treat the Client secret like a password.

If you ever click `Rotate` on the secret, the old secret stops working immediately and you must save the new one on Vulpdex.

## 5. Enter the credentials on Vulpdex

1. Open the Vulpdex web page and select the `Spotify` tab.
2. Paste the Client ID into the `Client ID` field next to this guide. Paste the Client secret into the `Client secret` field. Do not add spaces or line breaks at either end.
3. Leave the `Refresh token` field blank. Vulpdex fills the token when a person signs in under `Add User`.
4. Press `Save credentials`. The message under the buttons reports whether the save worked. An empty field keeps the value already stored, so you can change only the secret later.
5. Press `Test connection`.

Success looks like a message naming the Spotify account and a scope list. The account is the display name of the signed-in Spotify user. The scopes are the permissions Vulpdex requested, and the list should include `user-modify-playback-state` and `user-read-playback-state`. The page never shows the secret or refresh token in clear, only whether they are stored.

Test connection needs a signed-in user before it can report an account. If you have not added anyone yet, the account may be blank or the test may say Spotify is not configured. Finish step 6, then press `Test connection` again. A failed test before the first user is added is expected and does not mean your Client ID is wrong.

If the test reports `invalid_client`, the Client secret is wrong. Copy it again from `View client secret` and save. If it reports an HTTP 403 or `User not authorized`, the account is not listed under Users Management yet, so go to step 6.

## 6. Add each person

Development mode only lets Spotify accounts that you list in the dashboard sign in. Knowing the Client ID is not enough. List every person before they try to log in.

1. In the dashboard, open your app, click `Settings`, then open the `Users Management` tab. Some dashboard versions label this tab `User Management`.
2. Click `Add new user`.
3. Enter that person's name and the exact email address on their Spotify account. If they sign in with Google or Facebook, use the email shown in their Spotify account settings, not a different alias. The match is exact, including case.
4. Click `Add user`. Repeat for each person. The owner counts toward the limit of 5.

Then add them on the device:

1. On the Vulpdex `Spotify` tab, press `Add User with Spotify`.
2. A browser window opens at Spotify. Log in as that person, not as the app owner, unless the owner is the person you are adding.
3. Review the permissions and click `Agree` or `Allow`. The page bounces through the GitHub callback and returns to the device.
4. The account appears in the Users table. Repeat for each person, then press `Test connection` again.

Each person should use their own account. A shared account works technically, but it mixes everyone's playlists, history and playback into one identity.

## 7. Troubleshooting

`redirect_uri: Not matching configuration`: the Redirect URI in the dashboard is not identical to the one Vulpdex sends. Check for `http` instead of `https`, a trailing slash, a typo in the path, a missing `Add` click, or a save that did not go through. Copy the exact string from this guide, add it with `Add`, and click `Save`. Also open the callback page directly. If it returns 404, the GitHub Pages site is not live.

`invalid_client`: the Client secret is wrong. It may belong to another app, it may have been rotated, or it may have picked up a space or newline when copied. Reveal it again with `View client secret`, copy the whole value, paste it into Vulpdex and press `Save credentials`.

`User not authorized` or an HTTP 403 with `User not registered in the Developer Dashboard`: that Spotify account is not listed under Users Management, or the email you entered does not match the account exactly. Add the exact profile email, then sign out of Spotify in the browser and sign in again before retrying.

Playback controls do nothing or Spotify says Premium is required: the account signed in on the device is not Premium. Free accounts can authenticate, but Spotify rejects play, pause, skip, volume and transfer requests from them. Sign in with a Premium account, or upgrade that account. The app owner also needs Premium while the app is in development mode.

The page says Spotify is not configured: the credentials were not saved, the save failed, or no user has signed in yet. Press `Save credentials` again and check the message. Then add a user in step 6. An empty field keeps the stored value, so re-entering both values is safe.

The login returns to the wrong address, or the callback page says the address is not a private LAN device: the device was opened through a public address, a tunnel, or a different network. Open Vulpdex using the device's own LAN address, such as `http://192.168.x.x`, `http://10.x.x.x`, `http://172.16.x.x` through `http://172.31.x.x`, or a `.local` name. Make sure the phone or computer doing the login is on the same Wi-Fi network as the device.

`Add new user` is refused or the user limit is reached: the app already has 5 authenticated users. Remove someone under Users Management, or use a different Spotify account for the app owner.

## 8. Security notes

The Client secret is stored in the device's flash memory and is masked in the web page. It is never displayed in clear after you save it, and it is never written to the log. Do not put it in a screenshot, a chat message, a GitHub issue or a support post.

If the secret leaks, open the app's `Settings` in the Spotify dashboard, rotate the Client secret, and save the new value on Vulpdex. The old secret stops working at once.

The GitHub callback page only passes the one-time authorization code back to the device over your local network. It never receives or stores an access token or refresh token. Those tokens stay on the device and are exchanged there using the Client secret.

Do not expose the Vulpdex web page to the internet. Keep it on your LAN, and set the web PIN so nobody else on the network can change the Spotify credentials or the rest of the configuration.
