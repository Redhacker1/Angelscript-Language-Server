namespace irrlicht::Nodes
{
    shared enum KeyMapActions
    {
        Forward,
        Backward,
        Left,
        Right,
        Jump,
        Crouch,
        Count
    }

    shared class CamKeyMap
    {
        KeyMapActions action;
        KeyCode keyCode;

        CamKeyMap(KeyMapActions action, KeyCode keyCode)
        {
            this.action = action;
            this.keyCode = keyCode;
        }
    }

    shared class CameraFPSSceneNode : CameraSceneNode
    {
        CameraFPSSceneNode(ISceneNode@ parent, int id, float rotateSpeed = 100.0, float moveSpeed = 1.0, float jumpSpeed = 0.0, array<CamKeyMap>@ keyMap = null, bool noVerticalMovement = false)
        {
            super(parent, id, vector3df());

            MoveSpeed = moveSpeed / 1000.0f;

            recalculateViewArea();

            if(keyMap is null)
            {
                @keyMap = array<CamKeyMap>();
                keyMap.insertLast(CamKeyMap(KeyMapActions::Forward, KeyCode::KeyW));
                keyMap.insertLast(CamKeyMap(KeyMapActions::Backward, KeyCode::KeyS));
                keyMap.insertLast(CamKeyMap(KeyMapActions::Left, KeyCode::KeyA));
                keyMap.insertLast(CamKeyMap(KeyMapActions::Right, KeyCode::KeyD));
                keyMap.insertLast(CamKeyMap(KeyMapActions::Jump, KeyCode::Space));
                keyMap.insertLast(CamKeyMap(KeyMapActions::Crouch, KeyCode::Control));
            }
            else
            {
                @KeyMap = keyMap;
            }

            @KeyStates = array<bool>();
            KeyStates.resize(KeyMap.length());
            allKeysUp();

            RotateSpeed = rotateSpeed;
            JumpSpeed = jumpSpeed;
            NoVerticalMovement = noVerticalMovement;
        }

        void onFrame(uint timeMs)
        {
            bool camIsMe = cast<Camera@>(this) == getActiveCamera();

            if(firstUpdate)
            {
             
                firstUpdate = false;
            }

            // get time. only operate on valid camera
	        float timeDiff = 0.f;

            if(camIsMe)
            {
                // Handle input and movement for the camera here
                timeDiff = float(timeMs - LastAnimTime);
                LastAnimTime = timeMs;
            }

            // update position
            vector3df pos = getPosition();
            vector3df Target = getTarget();

            vector3df RelativeRotation = getRotation();

            if(camIsMe && HandleInput)
            {
                vector2di mouseDelta = InputHandler::MouseDelta();
                if(mouseDelta.X != 0 || mouseDelta.Y != 0)
                {
                    RelativeRotation.X *= -1.0f;
                    RelativeRotation.Y *= -1.0f;

                    RelativeRotation.Y += (0.5f - mouseDelta.X) * RotateSpeed;
                    RelativeRotation.X = clamp(RelativeRotation.X + (0.5f - mouseDelta.Y) * RotateSpeed,
                                                -MAX_VERTICAL_ANGLE,
                                                +MAX_VERTICAL_ANGLE
				                                );

                    RelativeRotation.X *= -1.0f;
				    RelativeRotation.Y *= -1.0f;
                }
            }

            matrix4 mat;
		    mat.setRotationDegrees(vector3df( RelativeRotation.X, RelativeRotation.Y, 0));
		    mat.transformVect(Target);
            vector3df movedir = Target;

            if (NoVerticalMovement)
			    movedir.Y = 0.f;

            movedir.normalize();

            if (HandleInput && camIsMe)
            {
                if (InputHandler::KeyboardKeyDown(KeyMap[0].keyCode))
                    pos += movedir * timeDiff * MoveSpeed;

                if (InputHandler::KeyboardKeyDown(KeyMap[1].keyCode))
                    pos -= movedir * timeDiff * MoveSpeed;

                // strafing
                vector3df strafevect = Target;
                strafevect = strafevect.crossProduct(UpVector);

                if (NoVerticalMovement)
				    strafevect.Y = 0.0f;

                strafevect.normalize();

                if (InputHandler::KeyboardKeyDown(KeyMap[2].keyCode))
                    pos += strafevect * timeDiff * MoveSpeed;

                if (InputHandler::KeyboardKeyDown(KeyMap[3].keyCode))
                    pos -= strafevect * timeDiff * MoveSpeed;

                // jumping ( need's a gravity , else it's a fly to the World-UpVector )
                if (InputHandler::KeyboardKeyDown(KeyMap[4].keyCode))
                {
                    pos += UpVector * timeDiff * JumpSpeed;
                }
            }

            // write translation
		    setPosition(pos);

            // write right target
            this.setTarget(Target);
        }

        //! Sets the rotation speed
        void setRotateSpeed(const float speed)
        {
            RotateSpeed = speed;	
        }

        void setMoveSpeed(const float speed)
        {
            MoveSpeed = speed;
        }

        void setTarget(const vector3df&in pos)
        {
            vector3df RelativeRotation = getRotation();
            updateAbsolutePosition();
            vector3df vect = pos - getAbsolutePosition();
            vect = vect.getHorizontalAngle();
            RelativeRotation.X = vect.X;
            RelativeRotation.Y = vect.Y;

            if (RelativeRotation.X > MAX_VERTICAL_ANGLE)
                RelativeRotation.X -= 360.0f;
        }

        void allKeysUp()
        {
            for(uint i = 0; i < KeyStates.length(); i++)
                KeyStates[i] = false;
        }

        private float MoveSpeed;
        private float RotateSpeed;
        private float JumpSpeed;
        private array<CamKeyMap>@ KeyMap;
        private array<bool>@ KeyStates;


        private bool NoVerticalMovement;

        private bool firstUpdate = true;
        bool HandleInput = true;

        int LastAnimTime = 0;
        private vector3df target;
        private float MAX_VERTICAL_ANGLE = 88.0f;
    }
}